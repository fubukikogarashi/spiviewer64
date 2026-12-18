// Image window: one image per window, navigation within its folder / archive
#include "app.h"
#include <cmath>
#include <set>
#include <dwmapi.h>

static const wchar_t* kImageClass = L"spiviewer64.Image";

struct LoadResult {
    int index;
    ImagePtr img;
    std::wstring err;
    bool memLimit = false;  // failed because of the memory limit
    bool temporary = false; // memory limit or unavailable reader: the file is not known to be broken
    bool forAnim = false;   // the bytes of an animated GIF (SpawnAnim), not an image
    std::unique_ptr<ImageAnim> anim;
};

// Background loads hand their results over through this queue, not through the message itself:
// a message posted just before the window is destroyed would be dropped together with the
// decoded image (whose memory would then stay counted against [Memory] LimitMB forever).
struct LoadSink {
    std::mutex m;
    HWND hwnd = nullptr;  // nullptr once the window is gone: results are released right away
    std::vector<LoadResult*> q;
};

struct ImageWin {
    HWND hwnd = nullptr;
    std::shared_ptr<LoadSink> sink = std::make_shared<LoadSink>();
    CollectionPtr coll;
    int index = -1;           // wanted image
    int displayedIndex = -1;  // image currently in img
    ImagePtr img;             // DIB-backed
    std::wstring err;
    int inflightIndex = -1;   // background load in progress
    int prefIndex = -1;       // prefetched (not displayed) image
    int prefTried = -1;       // last image a prefetch was started for
    bool memRetry = false;    // already retried the current image after freeing memory
    ImagePtr prefImg;
    int dir = 1;
    std::set<int> failed;     // images that could not be read: skipped when moving
    bool navigated = false;   // the wanted image was reached by next / prev (broken ones are skipped);
                              // an image the user opened directly shows its error instead

    bool fit = true;
    double zoom = 1.0;
    double sx = 0, sy = 0;  // scroll offset (display pixels) when the image exceeds the window
    ImagePtr scaled;        // downscaled cache (DIB) for zoom < 1

    bool firstImage = true;
    bool autoSize = true;      // follow image size until the user resizes / maximizes the window
    bool selfResizing = false;
    bool fsToggling = false;    // the full screen is being switched on / off (keeps the zoom)
    bool enlargeSmall = false;  // [View] SmallAt100: the user resized the window since this image opened
    int lastCw = 0, lastCh = 0;  // client size at the last WM_SIZE (not minimized)
    COLORREF loadBg = 0;       // background used to composite transparent pixels of the loaded images
    bool dragging = false;
    bool closeHot = false;      // the mouse is on the "×" ([設定] → [閉じるボタン（×）を表示する])
    bool closePressed = false;  // the left button went down on it (the window closes when it is released there)
    POINT dragStart = {};
    double dragSx = 0, dragSy = 0;
    int wheelAcc = 0;
    // WHEEL_PAGE / WHEEL_ZOOM_MAG / WHEEL_PAGE_REV: 2x magnifier while the wheel button is held (the view before it is restored on release)
    bool magnifying = false;
    bool mFit = true;
    double mZoom = 1.0, mSx = 0, mSy = 0;
    ImagePtr mScaled;
    bool fullscreen = false;
    WINDOWPLACEMENT wpPrev = {sizeof(WINDOWPLACEMENT)};
    // bookmarks (しおり) of the folder / archive, shared with the catalogs showing it (kept in its .spz)
    MarkSetPtr marks;
    std::wstring marksPath;
    bool marksWritable = false;
    HFONT msgFont = nullptr;  // message font at the DPI of the window's display (when not the main one's)
    int msgFontDpi = 0;
    // GIF / ANI: enlarged dot by dot unless [GIF画像も補間する]; animated ones play ([GIFアニメを再生する])
    bool isGif = false;          // the image shown is a .gif / .ani / .cur / .ico (dot by dot)
    std::unique_ptr<ImageAnim> anim;  // playing (or paused) animation of the image shown
    int animLoading = -1;        // index whose GIF bytes are being read
    bool animPaused = false;     // double-click: paused / playing (this window only; a new image plays)
    bool animDone = false;       // stopped on the last frame after the times the GIF asks for
    int animPlayed = 0;          // whole plays so far
    bool animSetting = true;     // [GIFアニメを再生する] as last seen (turned on again: all play)
    // right-click → [右に90度回転] / [左に90度回転]: quarter turns clockwise (0..3) of every image shown in this
    // window (not saved: a new window shows them unrotated). img holds the rotated pixels.
    int rot = 0;
    int rotIndex = -1;           // the image that was rotated ([次の画像でも回転を引き継ぐ] off: another one is shown unrotated)
    std::wstring rotSource;      // ... and its folder / archive (the rotation is never carried into another one)
    ImagePtr animRaw;            // rotated animation: its frame before rotating
};

static const UINT_PTR kDisplayTimer = 1;  // after the displays changed
static const UINT_PTR kAnimTimer = 2;     // next frame of an animated GIF

static ImageWin* GetWin(HWND h) { return (ImageWin*)GetWindowLongPtrW(h, GWLP_USERDATA); }

bool IsImageWindow(HWND h) {  // an image window of this spiviewer64 (not of another one)
    wchar_t cls[64];
    DWORD pid = 0;
    return GetClassNameW(h, cls, 64) && wcscmp(cls, kImageClass) == 0 && GetWindowThreadProcessId(h, &pid) &&
           pid == GetCurrentProcessId();
}

// ---------------------------------------------------------------------------
// Geometry
// ---------------------------------------------------------------------------
static void ClientSize(ImageWin* w, int& cw, int& ch) {
    RECT rc;
    GetClientRect(w->hwnd, &rc);
    cw = std::max<LONG>(1, rc.right);
    ch = std::max<LONG>(1, rc.bottom);
}

static double EffZoom(ImageWin* w) {
    if (!w->img) return 1.0;
    if (!w->fit) return w->zoom;
    int cw, ch;
    ClientSize(w, cw, ch);
    double z = std::min((double)cw / w->img->w, (double)ch / w->img->h);
    // small images: enlarged only with AutoFit, and with SmallAt100 only after the user resized the window
    if (!g_settings.autoFit || (g_settings.smallAt100 && !w->enlargeSmall)) z = std::min(z, 1.0);
    // a GIF enlarged dot by dot: whole multiples only (every image pixel the same size)
    if (z > 1.0 && w->isGif && !(g_settings.smoothZoomIn && g_settings.gifSmoothZoomIn)) z = std::floor(z);
    return std::max(z, 0.001);
}

struct Geo {
    double z;
    int dw, dh, ox, oy, cw, ch;
};

static Geo Geometry(ImageWin* w) {
    Geo g;
    ClientSize(w, g.cw, g.ch);
    g.z = EffZoom(w);
    g.dw = w->img ? std::max(1, (int)std::lround(w->img->w * g.z)) : 0;
    g.dh = w->img ? std::max(1, (int)std::lround(w->img->h * g.z)) : 0;
    w->sx = std::max(0.0, std::min(w->sx, (double)std::max(0, g.dw - g.cw)));
    w->sy = std::max(0.0, std::min(w->sy, (double)std::max(0, g.dh - g.ch)));
    g.ox = g.dw <= g.cw ? (g.cw - g.dw) / 2 : -(int)std::lround(w->sx);
    g.oy = g.dh <= g.ch ? (g.ch - g.dh) / 2 : -(int)std::lround(w->sy);
    return g;
}

static void UpdateTitle(ImageWin* w) {
    std::wstring t;
    if (w->index >= 0 && w->index < (int)w->coll->items.size()) {
        const Item& it = w->coll->items[w->index];
        t = it.inArchive ? FileNameOf(it.name) : it.name;
        if (w->displayedIndex != w->index) {
            t += L"  " + T("img.loading");
        } else if (w->img) {
            t += L"  " + TF("img.size", {std::to_wstring(w->img->w), std::to_wstring(w->img->h)});
            t += L"  " + TF("img.zoom", {std::to_wstring((int)std::lround(EffZoom(w) * 100))});
            if (w->rot) t += L"  " + TF("img.rotation", {std::to_wstring(w->rot * 90)});
            if (w->anim && w->animPaused) t += L"  " + T("img.paused");
        }
        if (w->coll->isArchive) t += L"  [" + FileNameOf(w->coll->source) + L"]";
    }
    t += L" - " APP_NAME;
    SetWindowTextIfChanged(w->hwnd, t);
}

// Resize the window to the image (the first image, and later ones until the user resizes the window).
static void ResizeToImage(ImageWin* w) {
    if (!w->img || w->fullscreen || IsZoomed(w->hwnd)) return;
    HMONITOR mon = MonitorFromWindow(w->hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = {sizeof mi};
    GetMonitorInfoW(mon, &mi);
    RECT wa = mi.rcWork;
    DWORD st = (DWORD)GetWindowLongW(w->hwnd, GWL_STYLE), ex = (DWORD)GetWindowLongW(w->hwnd, GWL_EXSTYLE);
    RECT fr = {0, 0, 0, 0};
    // frame size at the window's own DPI (per-monitor aware window on a display with other scaling)
    typedef UINT(WINAPI * PFN_GetDpiForWindow)(HWND);
    typedef BOOL(WINAPI * PFN_AdjustForDpi)(LPRECT, DWORD, BOOL, DWORD, UINT);
    static auto getDpi = (PFN_GetDpiForWindow)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow");
    static auto adjust = (PFN_AdjustForDpi)GetProcAddress(GetModuleHandleW(L"user32.dll"), "AdjustWindowRectExForDpi");
    UINT dpi = getDpi ? getDpi(w->hwnd) : 0;
    if (!(adjust && dpi && adjust(&fr, st, FALSE, ex, dpi))) AdjustWindowRectEx(&fr, st, FALSE, ex);
    int fw = fr.right - fr.left, fh = fr.bottom - fr.top;
    int maxCw = (wa.right - wa.left) - fw, maxCh = (wa.bottom - wa.top) - fh;
    double z = std::min(1.0, std::min((double)maxCw / w->img->w, (double)maxCh / w->img->h));
    int cw = std::max(WindowScale(w->hwnd, 240), (int)(w->img->w * z));
    int ch = std::max(WindowScale(w->hwnd, 160), (int)(w->img->h * z));
    int W = cw + fw, H = ch + fh;
    RECT cur;
    GetWindowRect(w->hwnd, &cur);
    int x = cur.left, y = cur.top;
    // a window the user put across the border of two displays stays there while all of it is on
    // the displays; otherwise it is moved onto the display it is mostly on
    RECT nr = {x, y, x + W, y + H};
    if (!RectOnDisplays(nr, WindowScale(w->hwnd, 8))) {
        if (x + W > wa.right) x = std::max<LONG>(wa.left, wa.right - W);
        if (y + H > wa.bottom) y = std::max<LONG>(wa.top, wa.bottom - H);
        if (x < wa.left) x = wa.left;
        if (y < wa.top) y = wa.top;
    }
    w->selfResizing = true;
    SetWindowPos(w->hwnd, nullptr, x, y, W, H, SWP_NOZORDER | SWP_NOACTIVATE);
    w->selfResizing = false;
}

// ---------------------------------------------------------------------------
// Loading (one background load at a time; next image is prefetched)
// ---------------------------------------------------------------------------
static int NextImage(ImageWin* w, int from, int d) {
    const auto& items = w->coll->items;
    for (int i = from + d; i >= 0 && i < (int)items.size(); i += d)
        if (items[i].kind == ItemKind::Image && !w->failed.count(i)) return i;
    return -1;
}

static void Spawn(ImageWin* w, int index) {
    w->inflightIndex = index;
    std::shared_ptr<LoadSink> sink = w->sink;
    Item it = w->coll->items[index];
    COLORREF bg = Theme().imageBg;
    w->loadBg = bg;
    std::thread([sink, index, it, bg]() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        auto r = new LoadResult{index, nullptr, std::wstring()};
        SetAllocateDib(true);  // decode straight into a display bitmap (no second copy)
        ImagePtr im = LoadItemImage(it, bg, &r->err);
        SetAllocateDib(false);
        r->memLimit = MemoryLimitHit();
        r->temporary = TemporaryFailure();
        if (im) {
            r->img = MakeDibImage(im);
            if (!r->img) r->err = T("err.no_dib");
        }
        im.reset();
        {
            std::lock_guard<std::mutex> lk(sink->m);
            if (sink->hwnd) {
                sink->q.push_back(r);
                r = nullptr;
                PostMessageW(sink->hwnd, WM_APP_IMAGE, 0, 0);
            }
        }
        delete r;  // the window was closed: release the image at once
        CoUninitialize();
    }).detach();
}

static void EndMagnify(ImageWin* w, bool restore);

static void StopAnim(ImageWin* w, bool toFirstFrame);
static void SpawnAnim(ImageWin* w);

// GIF, cursors (.cur / .ani) and icons (.ico) are enlarged dot by dot; GIF and .ani are animated
static bool IsGifLike(const std::wstring& name) {
    const std::wstring e = ExtOf(name);
    return e == L"gif" || e == L"ani" || e == L"cur" || e == L"ico";
}
static bool CanAnimate(const std::wstring& name) {
    const std::wstring e = ExtOf(name);
    return e == L"gif" || e == L"ani";
}

// ---------------------------------------------------------------------------
// Rotation (quarter turns clockwise)
// ---------------------------------------------------------------------------
// Done in 64 x 64 blocks: reading and writing then stay in the CPU cache (about 3 times faster for
// large images than going through whole rows; it also runs for every frame of a rotated animation).
static void RotateInto(const Image& s, Image& d, int q) {
    GdiFlush();  // d may be a display bitmap
    const int kBlock = 64;
    for (int by = 0; by < s.h; by += kBlock) {
        const int ey = std::min(by + kBlock, s.h);
        for (int bx = 0; bx < s.w; bx += kBlock) {
            const int ex = std::min(bx + kBlock, s.w);
            for (int y = by; y < ey; y++) {
                const uint32_t* row = s.px + (size_t)y * s.w;
                for (int x = bx; x < ex; x++) {
                    int dx, dy;
                    if (q == 1) { dx = s.h - 1 - y; dy = x; }               // right (clockwise)
                    else if (q == 2) { dx = s.w - 1 - x; dy = s.h - 1 - y; }
                    else { dx = y; dy = s.w - 1 - x; }                       // left
                    d.px[(size_t)dy * d.w + dx] = row[x];
                }
            }
        }
    }
}

static ImagePtr RotateImage(const Image& s, int q) {
    ImagePtr d = (q & 1) ? Image::CreateDib(s.h, s.w) : Image::CreateDib(s.w, s.h);
    if (d) RotateInto(s, *d, q);
    return d;  // nullptr: no memory for it (over [Memory] LimitMB)
}

static void Apply(ImageWin* w, const ImagePtr& img, const std::wstring& err, int index) {
    EndMagnify(w, false);  // another image: the magnifier ends with it
    StopAnim(w, false);
    w->animPaused = false;  // the next image plays again
    w->isGif = img && index >= 0 && index < (int)w->coll->items.size() && IsGifLike(w->coll->items[index].name);
    w->img = img;
    // The rotation stays for the same image (e.g. F5) and, with [次の画像でも回転を引き継ぐ], for the
    // other images of the same folder / archive; otherwise the image is shown unrotated.
    if (w->rot && index != w->rotIndex && (!g_settings.keepRotation || w->coll->source != w->rotSource)) w->rot = 0;
    if (img && w->rot) {
        ImagePtr r = RotateImage(*img, w->rot);
        if (r) w->img = r;
        else w->rot = 0;  // no memory for the rotated copy: shown unrotated (the title says so too)
    }
    if (w->rot) w->rotIndex = index;
    w->err = err;
    w->displayedIndex = index;
    w->scaled.reset();
    w->fit = true;
    w->zoom = 1.0;
    w->sx = w->sy = 0;
    w->enlargeSmall = false;  // a small image opens at 100 % ([View] SmallAt100)
    if (img && (w->firstImage || w->autoSize)) {
        w->firstImage = false;
        ResizeToImage(w);
    }
    UpdateTitle(w);
    InvalidateRect(w->hwnd, nullptr, FALSE);
    SpawnAnim(w);
}

// ---------------------------------------------------------------------------
// Animated GIF: the bytes are read in the background, the frames are composed here (one at a time)
// ---------------------------------------------------------------------------
static void SpawnAnim(ImageWin* w) {
    if (!g_settings.gifAnimation || !w->isGif || !w->img || w->anim || w->displayedIndex != w->index) return;
    if (!CanAnimate(w->coll->items[w->displayedIndex].name)) return;
    if (w->animLoading == w->displayedIndex) return;
    const int index = w->displayedIndex;
    w->animLoading = index;
    std::shared_ptr<LoadSink> sink = w->sink;
    Item it = w->coll->items[index];
    std::thread([sink, index, it]() {
        auto r = new LoadResult{index, nullptr, std::wstring()};
        r->forAnim = true;
        r->anim = ImageAnim::Read(it);
        {
            std::lock_guard<std::mutex> lk(sink->m);
            if (sink->hwnd) {
                sink->q.push_back(r);
                r = nullptr;
                PostMessageW(sink->hwnd, WM_APP_IMAGE, 0, 0);
            }
        }
        delete r;
    }).detach();
}

// Draws a frame of the animation into img (rotated like the window).
static bool RenderFrame(ImageWin* w, int frame) {
    GdiFlush();
    if (!w->rot) return w->anim->Render(frame, *w->img, w->loadBg);
    if (!w->animRaw) w->animRaw = Image::Create(w->anim->Width(), w->anim->Height());
    if (!w->animRaw || !w->anim->Render(frame, *w->animRaw, w->loadBg)) return false;
    RotateInto(*w->animRaw, *w->img, w->rot);
    return true;
}

static void NextFrameTimer(ImageWin* w) {
    if (w->anim && !w->animPaused && !w->animDone) SetTimer(w->hwnd, kAnimTimer, (UINT)w->anim->DelayMs(), nullptr);
    else KillTimer(w->hwnd, kAnimTimer);
}

// Shows frame 0 and starts playing (the bytes of the GIF shown arrived).
static void StartAnim(ImageWin* w, std::unique_ptr<ImageAnim> a) {
    if (!a || !g_settings.gifAnimation || !w->isGif || !w->img || w->anim) return;
    if (!a->Open()) return;  // one frame only (or it cannot be decoded): stays as it is
    const int dw = (w->rot & 1) ? a->Height() : a->Width(), dh = (w->rot & 1) ? a->Width() : a->Height();
    ImagePtr old = w->img, out = w->img;
    if (out->w != dw || out->h != dh) {  // the first frame does not cover the whole GIF
        out = Image::CreateDib(dw, dh);
        if (!out) return;
    }
    w->img = out;
    w->anim = std::move(a);
    w->animRaw.reset();
    if (!RenderFrame(w, 0)) {
        w->anim.reset();
        w->animRaw.reset();
        w->img = old;
        return;
    }
    if (out != old) {
        w->scaled.reset();
        UpdateTitle(w);
    }
    w->animDone = false;
    w->animPlayed = 0;
    InvalidateRect(w->hwnd, nullptr, FALSE);
    NextFrameTimer(w);
}

// Ends the animation (another image, [GIFアニメを再生する] off ...). toFirstFrame: the first frame stays shown.
static void StopAnim(ImageWin* w, bool toFirstFrame) {
    KillTimer(w->hwnd, kAnimTimer);
    w->animLoading = -1;
    if (!w->anim) return;
    if (toFirstFrame && w->img && w->anim->Current() != 0) {
        RenderFrame(w, 0);
        w->scaled.reset();
        InvalidateRect(w->hwnd, nullptr, FALSE);
    }
    w->anim.reset();  // canvas and GIF bytes released
    w->animRaw.reset();
    w->animDone = false;
    UpdateTitle(w);
}

// Not seen at all: minimized, or on another virtual desktop (Windows "cloaks" those windows).
static bool AnimHidden(HWND h) {
    if (IsIconic(h) || !IsWindowVisible(h)) return true;
    DWORD cloaked = 0;
    return SUCCEEDED(DwmGetWindowAttribute(h, 14 /* DWMWA_CLOAKED */, &cloaked, sizeof cloaked)) && cloaked;
}

static void AnimTick(ImageWin* w) {
    if (!w->anim || w->animPaused || w->animDone || !w->img) { KillTimer(w->hwnd, kAnimTimer); return; }
    // not seen: no frames are made (checked again a moment later; shown again, it goes on from there)
    if (AnimHidden(w->hwnd)) { SetTimer(w->hwnd, kAnimTimer, 250, nullptr); return; }
    int next = w->anim->Current() + 1;
    if (next >= w->anim->Frames()) {
        w->animPlayed++;
        if (w->anim->Plays() && w->animPlayed >= w->anim->Plays()) {  // played as often as the GIF asks
            w->animDone = true;
            KillTimer(w->hwnd, kAnimTimer);
            return;
        }
        next = 0;
    }
    if (!RenderFrame(w, next)) {  // a broken frame: the animation ends there
        KillTimer(w->hwnd, kAnimTimer);
        w->animDone = true;
        return;
    }
    {  // the next frame: only where the image is (the margins around it stay)
        const Geo g = Geometry(w);
        RECT r = {std::max(0, g.ox), std::max(0, g.oy), std::min(g.cw, g.ox + g.dw), std::min(g.ch, g.oy + g.dh)};
        if (r.right > r.left && r.bottom > r.top) InvalidateRect(w->hwnd, &r, FALSE);
    }
    NextFrameTimer(w);
}

// Double-click on an animated GIF: pause / play (a stopped one plays again from the first frame).
static void ToggleAnim(ImageWin* w) {
    if (!w->anim) return;
    if (w->animDone) {
        w->animDone = false;
        w->animPaused = false;
        w->animPlayed = 0;
        if (RenderFrame(w, 0)) InvalidateRect(w->hwnd, nullptr, FALSE);
    } else {
        w->animPaused = !w->animPaused;
    }
    NextFrameTimer(w);
    UpdateTitle(w);
}

static void Kick(ImageWin* w) {
    if (w->inflightIndex >= 0) return;
    if (w->displayedIndex != w->index) {
        if (w->prefImg && w->prefIndex == w->index) {
            ImagePtr im = w->prefImg;
            w->prefImg.reset();
            w->prefIndex = -1;
            Apply(w, im, std::wstring(), w->index);
        } else {
            Spawn(w, w->index);
            return;
        }
    }
    if (!g_settings.prefetch) return;  // memory saving: keep only the displayed image
    int nx = NextImage(w, w->index, w->dir);
    if (nx >= 0 && nx != w->prefIndex && nx != w->prefTried) {
        // Near the memory limit, do not prefetch (keep room for the image actually shown next).
        const uint64_t lim = ImageMemoryLimit();
        if (lim && ImageMemoryUsed() + (w->img ? w->img->Bytes() : 0) > lim / 10 * 9) return;
        w->prefImg.reset();
        w->prefIndex = -1;
        w->prefTried = nx;  // try each image once (a failed prefetch is not repeated)
        Spawn(w, nx);
    }
}

static void Go(ImageWin* w, int index, int dir, bool navigated = true) {
    if (index < 0 || index >= (int)w->coll->items.size()) return;
    w->index = index;
    w->dir = dir;
    w->navigated = navigated;
    w->prefTried = -1;
    w->memRetry = false;
    if (w->prefImg && w->prefIndex == index) {
        ImagePtr im = w->prefImg;
        w->prefImg.reset();
        w->prefIndex = -1;
        Apply(w, im, std::wstring(), index);
    } else {
        UpdateTitle(w);
    }
    Kick(w);
}

static void Step(ImageWin* w, int d) {
    int nx = NextImage(w, w->index, d);
    if (nx < 0) { MessageBeep(MB_OK); return; }
    Go(w, nx, d);
}

// Bookmarks (しおり): M sets / removes the bookmark of this image, B / Shift+B goes to the next /
// previous bookmarked image (from the end it starts again at the other end).
static uint32_t MarkOfIndex(ImageWin* w, int i) {
    if (!w->marks || i < 0 || i >= (int)w->coll->items.size() || w->coll->items[i].kind != ItemKind::Image) return 0;
    return w->marks->Get(ThumbKey(w->coll->items[i]));
}

static void ToggleMark(ImageWin* w) {
    const int i = w->index;
    if (!w->marks || !w->marksWritable || i < 0 || i >= (int)w->coll->items.size() ||
        w->coll->items[i].kind != ItemKind::Image) {
        MessageBeep(MB_OK);
        return;
    }
    const std::wstring key = ThumbKey(w->coll->items[i]);
    {
        std::lock_guard<std::mutex> lk(w->marks->m);
        auto f = w->marks->marks.find(key);
        if (f != w->marks->marks.end()) w->marks->marks.erase(f);
        else w->marks->marks[key] = MarkFromColor(g_settings.bookmarkColor);  // [Display] BookmarkColor
    }
    InvalidateRect(w->hwnd, nullptr, FALSE);
    MarksChanged(w->marksPath, *w->coll, w->marks);
}

static void SetMarkColor(ImageWin* w, int color) {  // [しおりの色] → a color
    const int i = w->index;
    if (!w->marks || !w->marksWritable || i < 0 || i >= (int)w->coll->items.size() ||
        w->coll->items[i].kind != ItemKind::Image || color < 0 || color >= ICON_COLOR_COUNT) {
        MessageBeep(MB_OK);
        return;
    }
    {
        std::lock_guard<std::mutex> lk(w->marks->m);
        w->marks->marks[ThumbKey(w->coll->items[i])] = MarkFromColor(color);
    }
    InvalidateRect(w->hwnd, nullptr, FALSE);
    MarksChanged(w->marksPath, *w->coll, w->marks);
}

static void GoMark(ImageWin* w, int dir) {
    const int n = (int)w->coll->items.size();
    if (!w->marks || n == 0) return;
    for (int k = 1; k <= n; k++) {
        int i = ((w->index + dir * k) % n + n) % n;
        if (i != w->index && MarkOfIndex(w, i) && !w->failed.count(i)) {
            Go(w, i, dir);
            return;
        }
    }
    MessageBeep(MB_OK);  // no other bookmarked image
}

static void GoEdge(ImageWin* w, bool last) {
    int i = last ? NextImage(w, (int)w->coll->items.size(), -1) : NextImage(w, -1, 1);
    if (i >= 0 && i != w->index) Go(w, i, last ? -1 : 1);
}

// Shows another folder / archive in this window (its image `index`). Loads still running for the old
// list go to the old sink and are dropped there; bookmarks are those of the new list.
static void SwitchCollection(ImageWin* w, const CollectionPtr& c, int index) {
    EndMagnify(w, false);
    StopAnim(w, false);
    {
        std::lock_guard<std::mutex> lk(w->sink->m);
        w->sink->hwnd = nullptr;
        for (LoadResult* r : w->sink->q) delete r;
        w->sink->q.clear();
    }
    w->sink = std::make_shared<LoadSink>();
    {
        std::lock_guard<std::mutex> lk(w->sink->m);
        w->sink->hwnd = w->hwnd;
    }
    w->inflightIndex = -1;
    w->animLoading = -1;
    w->coll = c;
    w->failed.clear();
    w->prefImg.reset();
    w->prefIndex = -1;
    w->prefTried = -1;
    w->displayedIndex = -1;
    w->img.reset();
    w->scaled.reset();
    w->err.clear();
    w->rotIndex = -1;  // the rotation is not carried into another archive (Apply)
    w->marks.reset();
    w->marksPath.clear();
    w->marksWritable = false;
    if (MarksReadable(*c)) {
        w->marksPath = ThumbCachePath(*c);
        w->marks = AcquireMarks(w->marksPath);
        w->marksWritable = MarksWritable(*c);
    }
    InvalidateRect(w->hwnd, nullptr, FALSE);
    Go(w, index, 1);  // navigated: unreadable images at the start are passed over
}

// Tab / Page Down (dir 1), Shift+Tab / Page Up (dir -1): the first image of the next / previous archive
// in the catalog list of the folder (the folder holding the archive shown, or the folder of the images
// shown), in the catalog's order. Archives that cannot be read or hold no image are passed over. At the
// first / last archive nothing happens (no wrap-around).
static void GoArchive(ImageWin* w, int dir) {
    const Collection& cur = *w->coll;
    std::wstring folder, anchor;  // anchor: the archive shown, or the image shown
    if (cur.isArchive) {
        folder = ParentOf(cur.source);
        anchor = FileNameOf(cur.source);
    } else {
        if (w->index < 0 || w->index >= (int)cur.items.size()) return;
        folder = cur.source;
        anchor = FileNameOf(cur.items[w->index].path);
    }
    CollectionPtr list = BuildFolderCollection(folder, nullptr);  // sorted like the catalog
    if (!list) return;
    const int n = (int)list->items.size();
    int pos = -1;
    for (int i = 0; i < n && pos < 0; i++)
        if (_wcsicmp(list->items[i].name.c_str(), anchor.c_str()) == 0) pos = i;
    if (pos < 0) return;  // no longer in the folder
    HCURSOR oldCursor = SetCursor(LoadCursor(nullptr, IDC_WAIT));
    for (int i = pos + dir; i >= 0 && i < n; i += dir) {
        const Item& it = list->items[i];
        if (it.kind != ItemKind::Archive || ExtOf(it.name) == L"spz") continue;  // .spz: the cache of an archive
        CollectionPtr c = BuildArchiveCollection(it.path, nullptr);
        if (!c) continue;
        for (int j = 0; j < (int)c->items.size(); j++) {
            if (c->items[j].kind != ItemKind::Image) continue;
            SetCursor(oldCursor);
            SwitchCollection(w, c, j);
            return;
        }
    }
    SetCursor(oldCursor);
}

// ---------------------------------------------------------------------------
// Zoom / pan
// ---------------------------------------------------------------------------
static void ZoomTo(ImageWin* w, double nz, int ax, int ay) {
    if (!w->img) return;
    Geo g = Geometry(w);
    nz = std::max(0.01, std::min(nz, 64.0));
    double ix = (ax - g.ox) / g.z, iy = (ay - g.oy) / g.z;
    w->fit = false;
    w->zoom = nz;
    w->sx = ix * nz - ax;
    w->sy = iy * nz - ay;
    w->scaled.reset();
    UpdateTitle(w);
    InvalidateRect(w->hwnd, nullptr, FALSE);
}

// Zoom levels for the wheel and +/-: enlarging 100 -> 200 -> 300 -> 400 % (max),
// reducing 75 -> 50 -> 25 -> 10 % (min). The window size does not change.
// The size that fits the window is a level too when it lies between 10 % and 100 % and is not one
// of them (e.g. 84 %: 100 -> 84 -> 75 -> 50 ...; at 75 % nothing is added, so no step is a repeat).
static const double kZoomLevels[] = {0.10, 0.25, 0.50, 0.75, 1.0, 2.0, 3.0, 4.0};

static double WindowFitZoom(ImageWin* w) {
    int cw, ch;
    ClientSize(w, cw, ch);
    return std::min((double)cw / w->img->w, (double)ch / w->img->h);
}

static void ZoomStep(ImageWin* w, int steps, int ax, int ay) {
    if (!w->img || steps == 0) return;
    const double cur = EffZoom(w);
    double z = cur;
    std::vector<double> levels(std::begin(kZoomLevels), std::end(kZoomLevels));
    const double fz = WindowFitZoom(w);
    const long fp = std::lround(fz * 100);  // as shown in the title
    bool same = false;
    for (double l : kZoomLevels) same = same || std::lround(l * 100) == fp;
    const bool withFit = fz > 0.10 && fz < 1.0 && !same;
    if (withFit) {
        levels.push_back(fz);
        std::sort(levels.begin(), levels.end());
    }
    const int n = (int)levels.size();
    for (; steps > 0; steps--) {  // next level above
        int i = 0;
        while (i < n && levels[i] <= z + 1e-6) i++;
        if (i < n) z = levels[i];
    }
    for (; steps < 0; steps++) {  // next level below
        int i = n - 1;
        while (i >= 0 && levels[i] >= z - 1e-6) i--;
        if (i >= 0) z = levels[i];
    }
    if (std::fabs(z - cur) < 1e-9) return;  // already at the limit
    if (withFit && std::fabs(z - fz) < 1e-9) {
        // the size that fits: back to "fit to window" (follows the window size again)
        w->fit = true;
        w->sx = w->sy = 0;
        w->scaled.reset();
        UpdateTitle(w);
        InvalidateRect(w->hwnd, nullptr, FALSE);
        return;
    }
    ZoomTo(w, z, ax, ay);
}

static void ZoomStepCenter(ImageWin* w, int steps) {
    int cw, ch;
    ClientSize(w, cw, ch);
    ZoomStep(w, steps, cw / 2, ch / 2);
}

// WHEEL_PAGE / WHEEL_ZOOM_MAG / WHEEL_PAGE_REV: while the wheel button is held, the image is shown at twice the current scale
// around the cursor (moving the mouse moves the magnified spot); released -> the previous view.
static void MagnifyAt(ImageWin* w, int px, int py) {
    if (!w->img) return;
    w->fit = w->mFit;  // geometry of the view before magnifying
    w->zoom = w->mZoom;
    w->sx = w->mSx;
    w->sy = w->mSy;
    Geo g = Geometry(w);
    double ix = std::max(0.0, std::min((double)w->img->w, (px - g.ox) / g.z));
    double iy = std::max(0.0, std::min((double)w->img->h, (py - g.oy) / g.z));
    double nz = std::min(g.z * 2.0, 64.0);
    w->fit = false;
    w->zoom = nz;
    w->sx = ix * nz - px;
    w->sy = iy * nz - py;
    InvalidateRect(w->hwnd, nullptr, FALSE);
}

static void BeginMagnify(ImageWin* w, int px, int py) {
    if (!w->img || w->magnifying) return;
    Geometry(w);  // clamp the current scroll position first
    w->mFit = w->fit;
    w->mZoom = w->zoom;
    w->mSx = w->sx;
    w->mSy = w->sy;
    w->mScaled = w->scaled;  // kept: no new reduction needed when the view comes back
    w->scaled.reset();
    w->magnifying = true;
    SetCapture(w->hwnd);
    MagnifyAt(w, px, py);
    UpdateTitle(w);
}

static void EndMagnify(ImageWin* w, bool restore) {
    if (!w->magnifying) return;
    w->magnifying = false;
    if (restore) {
        w->fit = w->mFit;
        w->zoom = w->mZoom;
        w->sx = w->mSx;
        w->sy = w->mSy;
        w->scaled = w->mScaled;
    }
    w->mScaled.reset();
    if (GetCapture() == w->hwnd) ReleaseCapture();
    UpdateTitle(w);
    InvalidateRect(w->hwnd, nullptr, FALSE);
}

static void SetFit(ImageWin* w) {
    w->fit = true;
    w->scaled.reset();
    UpdateTitle(w);
    InvalidateRect(w->hwnd, nullptr, FALSE);
}

static void Pan(ImageWin* w, double dx, double dy) {
    w->sx += dx;
    w->sy += dy;
    InvalidateRect(w->hwnd, nullptr, FALSE);
}

// [右に90度回転] / [左に90度回転] (dir +1 / -1). Four turns bring the image back. The window follows: sized
// for the rotated image while it follows the image size, else its width and height are swapped (kept on
// its display; not while maximized or full screen).
static void Rotate(ImageWin* w, int dir) {
    if (!w->img) return;
    EndMagnify(w, false);
    const int q = dir > 0 ? 1 : 3;
    ImagePtr r = RotateImage(*w->img, q);
    if (!r) {
        MessageBeep(MB_ICONWARNING);  // no memory for the rotated copy
        return;
    }
    w->img = r;
    w->rot = (w->rot + q) % 4;
    w->rotIndex = w->displayedIndex;
    w->rotSource = w->coll->source;
    if (!w->rot) w->animRaw.reset();  // (an animation rotated back: frames drawn directly again)
    w->scaled.reset();
    w->sx = w->sy = 0;
    if (w->autoSize) {
        ResizeToImage(w);  // a window that follows the image size: sized for the rotated image
    } else if (!w->fullscreen && !IsZoomed(w->hwnd) && !IsIconic(w->hwnd)) {  // sized by the user: width <-> height
        RECT cr, wr;
        GetClientRect(w->hwnd, &cr);
        GetWindowRect(w->hwnd, &wr);
        const int fw = (wr.right - wr.left) - cr.right, fh = (wr.bottom - wr.top) - cr.bottom;  // frame
        MONITORINFO mi = {sizeof mi};
        GetMonitorInfoW(MonitorFromWindow(w->hwnd, MONITOR_DEFAULTTONEAREST), &mi);
        const RECT wa = mi.rcWork;
        int W = std::min<int>(cr.bottom + fw, wa.right - wa.left), H = std::min<int>(cr.right + fh, wa.bottom - wa.top);
        int x = wr.left, y = wr.top;
        if (x + W > wa.right) x = std::max<int>(wa.left, wa.right - W);
        if (y + H > wa.bottom) y = std::max<int>(wa.top, wa.bottom - H);
        w->selfResizing = true;
        SetWindowPos(w->hwnd, nullptr, x, y, W, H, SWP_NOZORDER | SWP_NOACTIVATE);
        w->selfResizing = false;
    }
    UpdateTitle(w);
    InvalidateRect(w->hwnd, nullptr, FALSE);
}

static void ToggleFullscreen(ImageWin* w) {
    HWND h = w->hwnd;
    struct Flag { bool& f; explicit Flag(bool& x) : f(x) { f = true; } ~Flag() { f = false; } } toggling(w->fsToggling);
    DWORD style = (DWORD)GetWindowLongW(h, GWL_STYLE);
    if (!w->fullscreen) {
        MONITORINFO mi = {sizeof mi};
        if (!GetWindowPlacement(h, &w->wpPrev) || !GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTOPRIMARY), &mi))
            return;
        SetWindowLongW(h, GWL_STYLE, style & ~WS_OVERLAPPEDWINDOW);
        SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        w->fullscreen = true;
    } else {
        SetWindowLongW(h, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
        SetWindowPlacement(h, &w->wpPrev);
        SetWindowPos(h, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        w->fullscreen = false;
        KeepOnDisplays(h);  // the display it was on before the full screen may be gone
    }
    w->scaled.reset();
    InvalidateRect(h, nullptr, FALSE);
}

// The font of the messages ("loading...", errors). The image window is per-monitor DPI aware, so on
// a display whose scaling differs from the main display's, the UI font is scaled to that display.
static HFONT MessageFont(ImageWin* w) {
    const int dpi = WindowScale(w->hwnd, 96), sysDpi = DpiScale(96);
    if (dpi == sysDpi) return g_uiFont;
    if (w->msgFont && w->msgFontDpi == dpi) return w->msgFont;
    if (w->msgFont) DeleteObject(w->msgFont);
    w->msgFont = nullptr;
    LOGFONTW lf;
    if (GetObjectW(g_uiFont, sizeof lf, &lf) == sizeof lf) {
        lf.lfHeight = MulDiv(lf.lfHeight, dpi, sysDpi);
        lf.lfWidth = 0;
        w->msgFont = CreateFontIndirectW(&lf);
    }
    w->msgFontDpi = dpi;
    return w->msgFont ? w->msgFont : g_uiFont;
}

// ---------------------------------------------------------------------------
// Painting
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// Close button: a half-transparent "×" at the top left ([設定] → [閉じるボタン（×）を表示する], [View]
// CloseButton). Its size is [Display] CloseButtonSize (px at 100% scaling, at the window's own DPI; a square).
// It is not shown in a window less than twice as wide or as high as it.
// ---------------------------------------------------------------------------
static bool CloseButtonRect(ImageWin* w, RECT& r) {
    if (!g_settings.closeButton) return false;
    RECT rc;
    GetClientRect(w->hwnd, &rc);
    const int s = WindowScale(w->hwnd, g_settings.closeButtonSize);
    if (s <= 0 || rc.right < 2 * s || rc.bottom < 2 * s) return false;
    const int m = std::max(2, s / 4);
    r = RECT{m, m, m + s, m + s};
    return true;
}

static bool OnCloseButton(ImageWin* w, int x, int y) {
    RECT r;
    return CloseButtonRect(w, r) && PtInRect(&r, POINT{x, y});
}

static void InvalidateCloseButton(ImageWin* w) {
    RECT cr;
    if (CloseButtonRect(w, cr)) InvalidateRect(w->hwnd, &cr, FALSE);
}

// A dark disc with a white "×" (anti-aliased, premultiplied alpha), blended onto dc; more opaque under the mouse.
// The picture is made once for each size (and lighter / darker) and kept.
static HBITMAP CloseButtonBitmap(int s, bool hot) {
    static HBITMAP cache[2] = {nullptr, nullptr};
    static int cacheSize[2] = {0, 0};
    if (cache[hot] && cacheSize[hot] == s) return cache[hot];
    if (cache[hot]) DeleteObject(cache[hot]);
    cache[hot] = nullptr;
    cacheSize[hot] = 0;
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = s;
    bi.bmiHeader.biHeight = -s;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP hb = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!hb || !bits) {
        if (hb) DeleteObject(hb);
        return nullptr;
    }
    uint32_t* px = (uint32_t*)bits;
    const double c = s / 2.0, rad = s / 2.0 - 0.5;
    const double arm = s * 0.27;                    // half length of each stroke (along its diagonal)
    const double half = std::max(0.75, s / 16.0);  // half width of a stroke
    const double bgA = hot ? 0.72 : 0.42, fgA = hot ? 1.0 : 0.8;
    auto clamp01 = [](double v) { return v < 0 ? 0.0 : v > 1 ? 1.0 : v; };
    auto seg = [&](double along, double across) {  // distance to a stroke centred on the button
        const double a = std::fabs(along) - arm;
        return a <= 0 ? std::fabs(across) : std::sqrt(a * a + across * across);
    };
    for (int y = 0; y < s; y++) {
        for (int x = 0; x < s; x++) {
            const double dx = x + 0.5 - c, dy = y + 0.5 - c;
            const double disc = clamp01(rad - std::sqrt(dx * dx + dy * dy) + 0.5);
            const double u = (dx + dy) * 0.70710678, v = (dx - dy) * 0.70710678;
            const double cross = clamp01(half - std::min(seg(u, v), seg(v, u)) + 0.5);
            const double aX = fgA * cross, aB = bgA * disc;
            const double a = aX + aB * (1 - aX);  // white "×" over the black disc
            const uint32_t A = (uint32_t)std::lround(a * 255), C = (uint32_t)std::lround(aX * 255);
            px[(size_t)y * s + x] = (A << 24) | (C << 16) | (C << 8) | C;
        }
    }
    cache[hot] = hb;
    cacheSize[hot] = s;
    return hb;
}

static void DrawCloseButton(HDC dc, const RECT& r, bool hot) {
    const int s = r.right - r.left;
    if (s <= 0) return;
    HBITMAP hb = CloseButtonBitmap(s, hot);
    if (!hb) return;
    HDC src = CreateCompatibleDC(dc);
    HGDIOBJ o = SelectObject(src, hb);
    BLENDFUNCTION bf = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    GdiAlphaBlend(dc, r.left, r.top, s, s, src, 0, 0, s, s, bf);
    SelectObject(src, o);
    DeleteDC(src);
}

// Only the part to be painted (upd) is drawn: e.g. the "×" under the mouse does not draw the image again.
static void Paint(ImageWin* w, HDC hdc, const RECT& upd) {
    RECT rc, pr;
    GetClientRect(w->hwnd, &rc);
    if (rc.right <= 0 || rc.bottom <= 0 || !IntersectRect(&pr, &upd, &rc)) return;
    const int pw = pr.right - pr.left, ph = pr.bottom - pr.top;
    HDC mem = CreateCompatibleDC(hdc);
    HBITMAP bb = CreateCompatibleBitmap(hdc, pw, ph);
    HGDIOBJ oldBmp = SelectObject(mem, bb);
    SetViewportOrgEx(mem, -pr.left, -pr.top, nullptr);  // (drawn in client coordinates)
    HBRUSH bg = CreateSolidBrush(Theme().imageBg);
    FillRect(mem, &pr, bg);
    DeleteObject(bg);

    if (w->img && w->img->dib) {
        Geo g = Geometry(w);
        HDC src = CreateCompatibleDC(hdc);
        if (g.z < 1.0 && !w->anim) {  // (an animation changes every frame: drawn reduced directly)
            if (!w->scaled || w->scaled->w != g.dw || w->scaled->h != g.dh) {
                w->scaled.reset();
                ImagePtr s = ScaleImage(*w->img, g.dw, g.dh);
                if (s) w->scaled = MakeDibImage(s);
            }
        }
        if (g.z < 1.0 && w->scaled && !w->anim) {
            HGDIOBJ o = SelectObject(src, w->scaled->dib);
            int dx = std::max(0, g.ox), dy = std::max(0, g.oy);
            BitBlt(mem, dx, dy, std::min(g.dw, g.cw), std::min(g.dh, g.ch), src, g.ox < 0 ? -g.ox : 0,
                   g.oy < 0 ? -g.oy : 0, SRCCOPY);
            SelectObject(src, o);
        } else {
            HGDIOBJ o = SelectObject(src, w->img->dib);
            // Visible part of the destination, mapped back to whole source pixels.
            int dx0 = std::max(0, g.ox), dy0 = std::max(0, g.oy);
            int dx1 = std::min(g.cw, g.ox + g.dw), dy1 = std::min(g.ch, g.oy + g.dh);
            int sx0 = std::max(0, (int)std::floor((dx0 - g.ox) / g.z));
            int sy0 = std::max(0, (int)std::floor((dy0 - g.oy) / g.z));
            int sx1 = std::min(w->img->w, (int)std::ceil((dx1 - g.ox) / g.z));
            int sy1 = std::min(w->img->h, (int)std::ceil((dy1 - g.oy) / g.z));
            if (sx1 > sx0 && sy1 > sy0) {
                int ddx0 = g.ox + (int)std::lround(sx0 * g.z), ddy0 = g.oy + (int)std::lround(sy0 * g.z);
                int ddx1 = g.ox + (int)std::lround(sx1 * g.z), ddy1 = g.oy + (int)std::lround(sy1 * g.z);
                if (g.z == 1.0) {
                    BitBlt(mem, ddx0, ddy0, sx1 - sx0, sy1 - sy0, src, sx0, sy0, SRCCOPY);
                } else {
                    // enlarged: interpolated with [拡大表示時に補間する]; a GIF only with [GIF画像も補間する] too
                    const bool smoothUp = g_settings.smoothZoomIn && (!w->isGif || g_settings.gifSmoothZoomIn);
                    SetStretchBltMode(mem, (g.z < 1.0 || smoothUp) ? HALFTONE : COLORONCOLOR);
                    SetBrushOrgEx(mem, -pr.left, -pr.top, nullptr);
                    StretchBlt(mem, ddx0, ddy0, ddx1 - ddx0, ddy1 - ddy0, src, sx0, sy0, sx1 - sx0, sy1 - sy0,
                               SRCCOPY);
                }
            }
            SelectObject(src, o);
        }
        DeleteDC(src);
    } else {
        std::wstring msg;
        if (w->displayedIndex != w->index) msg = T("img.loading");
        else if (!w->err.empty()) msg = TF("img.load_failed", {w->err});
        if (!msg.empty()) {
            HGDIOBJ of = SelectObject(mem, MessageFont(w));
            SetBkMode(mem, TRANSPARENT);
            SetTextColor(mem, Theme().imageText);
            RECT r = rc;
            InflateRect(&r, -WindowScale(w->hwnd, 16), -WindowScale(w->hwnd, 16));
            RECT m = r;
            DrawTextW(mem, msg.c_str(), (int)msg.size(), &m, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX | DT_CALCRECT);
            r.top += (r.bottom - r.top - (m.bottom - m.top)) / 2;
            DrawTextW(mem, msg.c_str(), (int)msg.size(), &r, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
            SelectObject(mem, of);
        }
    }
    if (uint32_t mk = MarkOfIndex(w, w->index))  // bookmark (しおり) of this image
        DrawMarkRibbon(mem, rc.right - WindowScale(w->hwnd, 14), WindowScale(w->hwnd, 2), WindowScale(w->hwnd, 22), mk);
    RECT cr;
    if (CloseButtonRect(w, cr)) DrawCloseButton(mem, cr, w->closeHot || w->closePressed);
    BitBlt(hdc, pr.left, pr.top, pw, ph, mem, pr.left, pr.top, SRCCOPY);
    SelectObject(mem, oldBmp);
    DeleteObject(bb);
    DeleteDC(mem);
}

// ---------------------------------------------------------------------------
// Context menu
// ---------------------------------------------------------------------------
static void ShowContextMenu(ImageWin* w, POINT screenPt) {
    HMENU m = CreatePopupMenu();
    // the keys shown for next / previous follow [画像送りのキーを逆にする] (the two shortcut texts swap)
    std::wstring next = T("imgctx.next"), prev = T("imgctx.prev");
    if (g_settings.reverseKeys) {
        const size_t tn = next.find(L'\t'), tp = prev.find(L'\t');
        if (tn != std::wstring::npos && tp != std::wstring::npos) {
            const std::wstring n = next, p = prev;
            next = n.substr(0, tn) + p.substr(tp);
            prev = p.substr(0, tp) + n.substr(tn);
        }
    }
    AppendMenuW(m, MF_STRING, IDM_NEXT, next.c_str());
    AppendMenuW(m, MF_STRING, IDM_PREV, prev.c_str());
    AppendMenuW(m, MF_STRING, IDM_FIRST, T("imgctx.first").c_str());
    AppendMenuW(m, MF_STRING, IDM_LAST, T("imgctx.last").c_str());
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (w->fit ? MF_CHECKED : 0), IDM_FIT, T("imgctx.fit").c_str());
    AppendMenuW(m, MF_STRING, IDM_ACTUAL, T("imgctx.actual").c_str());
    AppendMenuW(m, MF_STRING, IDM_ZOOMIN, T("imgctx.zoomin").c_str());
    AppendMenuW(m, MF_STRING, IDM_ZOOMOUT, T("imgctx.zoomout").c_str());
    AppendMenuW(m, MF_STRING | (w->fullscreen ? MF_CHECKED : 0), IDM_FULLSCREEN, T("imgctx.fullscreen").c_str());
    AppendMenuW(m, MF_STRING | (w->img ? 0 : MF_GRAYED), IDM_ROTATE_RIGHT, T("imgctx.rotright").c_str());
    AppendMenuW(m, MF_STRING | (w->img ? 0 : MF_GRAYED), IDM_ROTATE_LEFT, T("imgctx.rotleft").c_str());
    if (w->anim)
        AppendMenuW(m, MF_STRING | (w->animPaused ? MF_CHECKED : 0), IDM_ANIM_PAUSE,
                    T(w->animDone ? "imgctx.animreplay" : "imgctx.animpause").c_str());
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    if (w->marks) {
        const bool can = w->marksWritable && w->index >= 0 && w->index < (int)w->coll->items.size();
        AppendMenuW(m, MF_STRING | (can ? 0 : MF_GRAYED), IDM_MARK_TOGGLE,
                    T(MarkOfIndex(w, w->index) ? "ctx.markoff" : "ctx.markon").c_str());
        HMENU cm = CreateMarkColorMenu(MarkOfIndex(w, w->index));
        UpdateMarkColorMenu(cm, MarkOfIndex(w, w->index), can);
        AppendMenuW(m, MF_POPUP | (can ? 0 : MF_GRAYED), (UINT_PTR)cm, T("ctx.markcolor").c_str());
        AppendMenuW(m, MF_STRING, IDM_MARK_NEXT, T("ctx.marknext").c_str());
        AppendMenuW(m, MF_STRING, IDM_MARK_PREV, T("ctx.markprev").c_str());
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    }
    AppendMenuW(m, MF_STRING, IDM_CATALOG, T("imgctx.catalog").c_str());
    AppendMenuW(m, MF_STRING, IDM_OPEN, T("imgctx.open").c_str());
    AppendMenuW(m, MF_STRING, IDM_REFRESH, T("ctx.refresh").c_str());
    HMENU set = CreatePopupMenu();
    AppendSettingsItems(set);
    AppendMenuW(m, MF_POPUP, (UINT_PTR)set, T("imgctx.settings").c_str());
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_CLOSE, T("imgctx.close").c_str());
    UpdateMenuChecks(set);
    TrackPopupMenu(m, TPM_RIGHTBUTTON, screenPt.x, screenPt.y, 0, w->hwnd, nullptr);
    DestroyMenu(m);
}

static void Reload(ImageWin* w) {
    EndMagnify(w, false);
    StopAnim(w, false);
    w->failed.clear();  // F5: try the broken ones again
    w->navigated = false;  // ... and show the error if the current one still cannot be read
    w->prefImg.reset();
    w->prefIndex = -1;
    w->prefTried = -1;
    w->displayedIndex = -1;
    w->img.reset();
    w->scaled.reset();
    UpdateTitle(w);
    InvalidateRect(w->hwnd, nullptr, FALSE);
    Kick(w);
}

static bool Command(ImageWin* w, int id) {
    int cw, ch;
    ClientSize(w, cw, ch);
    switch (id) {
        case IDM_NEXT: Step(w, 1); return true;
        case IDM_PREV: Step(w, -1); return true;
        case IDM_FIRST: GoEdge(w, false); return true;
        case IDM_LAST: GoEdge(w, true); return true;
        case IDM_FIT: SetFit(w); return true;
        case IDM_ACTUAL: ZoomTo(w, 1.0, cw / 2, ch / 2); return true;
        case IDM_ZOOMIN: ZoomStepCenter(w, 1); return true;
        case IDM_ZOOMOUT: ZoomStepCenter(w, -1); return true;
        case IDM_FULLSCREEN: ToggleFullscreen(w); return true;
        case IDM_ANIM_PAUSE: ToggleAnim(w); return true;
        case IDM_ROTATE_RIGHT: Rotate(w, 1); return true;
        case IDM_ROTATE_LEFT: Rotate(w, -1); return true;
        case IDM_CATALOG: OpenCatalogWindow(w->coll, w->index); return true;
        case IDM_REFRESH: Reload(w); return true;
        case IDM_CLOSE: DestroyWindow(w->hwnd); return true;
        case IDM_MARK_TOGGLE: ToggleMark(w); return true;
        case IDM_MARK_NEXT: GoMark(w, 1); return true;
        case IDM_MARK_PREV: GoMark(w, -1); return true;
        default:
            if (id >= IDM_MARK_COLOR_FIRST && id <= IDM_MARK_COLOR_LAST) {
                SetMarkColor(w, id - IDM_MARK_COLOR_FIRST);
                return true;
            }
            break;
    }
    return false;
}

static void OnLoaded(ImageWin* w, std::unique_ptr<LoadResult> r) {
    if (r->forAnim) {  // the bytes of the GIF shown (if it is still the one shown)
        if (w->animLoading == r->index) {
            w->animLoading = -1;
            if (r->index == w->displayedIndex) StartAnim(w, std::move(r->anim));
        }
        return;
    }
    w->inflightIndex = -1;
    if (r->index == w->index && w->displayedIndex != w->index && !r->img && r->memLimit && !w->memRetry &&
        (w->prefImg || w->img || w->scaled)) {
        // Over the memory limit: release this window's other images and try once more.
        w->memRetry = true;
        EndMagnify(w, false);
        StopAnim(w, false);
        w->mScaled.reset();
        w->prefImg.reset();
        w->prefIndex = -1;
        w->scaled.reset();
        w->img.reset();
        w->displayedIndex = -1;
        InvalidateRect(w->hwnd, nullptr, FALSE);
        Spawn(w, w->index);
        return;
    }
    if (!r->img && !r->temporary) w->failed.insert(r->index);  // broken / unreadable
    if (r->index == w->index && w->displayedIndex != w->index && !r->img && !r->temporary && w->navigated) {
        // Broken or unreadable image: skip it automatically (same direction, else back).
        int nx = NextImage(w, r->index, w->dir);
        int nd = w->dir;
        if (nx < 0) {
            nx = NextImage(w, r->index, -w->dir);
            nd = -w->dir;
        }
        if (nx >= 0) {
            Go(w, nx, nd);
            return;
        }
    }
    if (r->index == w->index && w->displayedIndex != w->index) {
        w->memRetry = false;
        Apply(w, r->img, r->err, r->index);
    } else if (r->img && g_settings.prefetch) {
        w->prefImg = r->img;
        w->prefIndex = r->index;
    }
    Kick(w);
}

// ---------------------------------------------------------------------------
// Window procedure
// ---------------------------------------------------------------------------
static LRESULT CALLBACK ImageProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    ImageWin* w = GetWin(hwnd);
    LRESULT themed = 0;
    if (ThemeHandleMessage(hwnd, msg, wp, lp, &themed)) return themed;
    switch (msg) {
        case WM_NCCREATE: {
            auto nw = new ImageWin();
            nw->hwnd = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)nw);
            break;
        }
        case WM_CREATE:
            AppWindowCreated(hwnd);
            DragAcceptFiles(hwnd, TRUE);
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_SIZING:
            if (w && !w->selfResizing) w->autoSize = false;
            break;
        case 0x02E0: {  // WM_DPICHANGED: moved to a display with other scaling (per-monitor aware window)
            const RECT* r = (const RECT*)lp;
            if (w && !w->fullscreen && r) {
                w->selfResizing = true;
                SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
                w->selfResizing = false;
            }
            if (w) w->scaled.reset();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_SIZE:
            // restored from the taskbar onto a display that is gone (minimized when it was removed)
            if (wp != SIZE_MINIMIZED && w && !w->fullscreen && IsWindowVisible(hwnd) && !ShownOnDisplays(hwnd))
                SetTimer(hwnd, kDisplayTimer, 100, nullptr);
            if (w && wp == SIZE_MAXIMIZED) w->autoSize = false;
            if (w && wp != SIZE_MINIMIZED) {
                const int cw = LOWORD(lp), ch = HIWORD(lp);
                const bool changed = w->lastCw && (cw != w->lastCw || ch != w->lastCh);  // not: restored from the taskbar
                w->lastCw = cw;
                w->lastCh = ch;
                // [画像をウインドウに自動で合わせる]: the user resized / maximized / restored the window,
                // so the image fits the new size (a zoom set with the wheel or +/- ends; the full screen
                // and spiviewer64's own resizing keep it)
                const bool byUser = changed && !w->selfResizing && !w->fsToggling && !w->magnifying;
                if (byUser) w->enlargeSmall = true;  // SmallAt100: from now on also small images fit the window
                if (byUser && g_settings.autoFit && !w->fit && w->img) {
                    w->fit = true;
                    w->sx = w->sy = 0;
                    w->scaled.reset();
                }
            }
            if (w && w->fit) UpdateTitle(w);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            Paint(w, dc, ps.rcPaint);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_APP_IMAGE: {
            std::vector<LoadResult*> got;
            {
                std::lock_guard<std::mutex> lk(w->sink->m);
                got.swap(w->sink->q);
            }
            for (LoadResult* r : got) OnLoaded(w, std::unique_ptr<LoadResult>(r));
            return 0;
        }
        case WM_APP_SETTINGS:
            ThemeApplyWindow(hwnd);
            // (the reduced copy of the image stays: no setting changes it; a new background loads it again below)
            if (!g_settings.gifAnimation) {
                StopAnim(w, true);  // [GIFアニメを再生する] off: back to the first frame, still
            } else if (!w->animSetting) {
                w->animPaused = false;  // turned on again: every window plays
                SpawnAnim(w);
            }
            w->animSetting = g_settings.gifAnimation;
            if (!g_settings.prefetch) {  // prefetch turned off: release the prefetched image now
                w->prefImg.reset();
                w->prefIndex = -1;
            } else {
                Kick(w);
            }
            // transparent pixels were composited onto the old background: decode again
            if (w->loadBg != Theme().imageBg && (w->img || w->prefImg)) Reload(w);
            UpdateTitle(w);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_KEYDOWN: {
            bool ctrl = GetKeyState(VK_CONTROL) < 0, shift = GetKeyState(VK_SHIFT) < 0;
            int cw, ch;
            ClientSize(w, cw, ch);
            switch (wp) {
                // [設定] → [画像送りのキーを逆にする]: → / Space / N show the previous image and ← / BackSpace / P
                // the next one (Shift+← / → pan as always)
                case VK_RIGHT:
                    if (shift) Pan(w, cw / 8.0, 0); else Step(w, g_settings.reverseKeys ? -1 : 1);
                    return 0;
                case VK_LEFT:
                    if (shift) Pan(w, -cw / 8.0, 0); else Step(w, g_settings.reverseKeys ? 1 : -1);
                    return 0;
                case VK_SPACE:
                case 'N':
                    Step(w, g_settings.reverseKeys ? -1 : 1);
                    return 0;
                case VK_BACK:
                case 'P':
                    Step(w, g_settings.reverseKeys ? 1 : -1);
                    return 0;
                case VK_TAB:  // (Alt+Tab belongs to Windows: Shift+Tab goes back)
                    if (!ctrl) { GoArchive(w, shift ? -1 : 1); return 0; }
                    break;
                case VK_NEXT: GoArchive(w, 1); return 0;
                case VK_PRIOR: GoArchive(w, -1); return 0;
                case VK_UP: Pan(w, 0, -ch / 8.0); return 0;
                case VK_DOWN: Pan(w, 0, ch / 8.0); return 0;
                case VK_HOME: GoEdge(w, false); return 0;
                case VK_END: GoEdge(w, true); return 0;
                case VK_ADD:
                case VK_OEM_PLUS: ZoomStepCenter(w, 1); return 0;
                case VK_SUBTRACT:
                case VK_OEM_MINUS: ZoomStepCenter(w, -1); return 0;
                case '0':
                case VK_NUMPAD0:
                case 'F':
                    SetFit(w);
                    return 0;
                case '1':
                case VK_NUMPAD1:
                    ZoomTo(w, 1.0, cw / 2, ch / 2);
                    return 0;
                case VK_RETURN: ToggleFullscreen(w); return 0;
                case VK_ESCAPE:
                    if (w->fullscreen) ToggleFullscreen(w); else DestroyWindow(hwnd);
                    return 0;
                case 'C':
                    if (!ctrl) { Command(w, IDM_CATALOG); return 0; }
                    break;
                case 'M':  // bookmark (しおり) of this image
                    if (!ctrl) { ToggleMark(w); return 0; }
                    break;
                case 'B':  // next / previous bookmarked image
                    if (!ctrl) { GoMark(w, shift ? -1 : 1); return 0; }
                    break;
                case VK_F5: Reload(w); return 0;
                case 'O':
                    if (ctrl) { HandleCommonCommand(hwnd, shift ? IDM_OPENFOLDER : IDM_OPEN); return 0; }
                    break;
                case 'W':
                    if (ctrl) { DestroyWindow(hwnd); return 0; }
                    break;
            }
            break;
        }
        case WM_MOUSEWHEEL: {
            // WHEEL_ZOOM / WHEEL_ZOOM_MAG: up = enlarge, down = reduce (centered on the cursor)
            // WHEEL_PAGE: up = previous image, down = next image; WHEEL_PAGE_REV: up = next, down = previous
            POINT pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(hwnd, &pt);
            w->wheelAcc += GET_WHEEL_DELTA_WPARAM(wp);
            int steps = w->wheelAcc / WHEEL_DELTA;
            w->wheelAcc -= steps * WHEEL_DELTA;
            if (!steps) return 0;
            if (w->magnifying) return 0;  // not while the magnifier is held
            if (WheelPages(g_settings.wheelMode)) {
                const bool upIsNext = g_settings.wheelMode == WHEEL_PAGE_REV;
                for (int i = 0; i < std::abs(steps); i++) Step(w, (steps > 0) == upIsNext ? 1 : -1);
            } else {
                ZoomStep(w, steps, pt.x, pt.y);
            }
            return 0;
        }
        case WM_MBUTTONDOWN:
            if (WheelMagnifies(g_settings.wheelMode)) {  // held: 2x around the cursor
                BeginMagnify(w, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
                return 0;
            }
            [[fallthrough]];
        case WM_LBUTTONDOWN:  // left or (WHEEL_ZOOM) wheel-button drag: move the image inside the window
            if (w->magnifying) return 0;
            if (msg == WM_LBUTTONDOWN && OnCloseButton(w, GET_X_LPARAM(lp), GET_Y_LPARAM(lp))) {
                w->closePressed = true;  // closed when released on it (moving off first cancels)
                SetCapture(hwnd);
                InvalidateCloseButton(w);
                return 0;
            }
            SetCapture(hwnd);
            w->dragging = true;
            w->dragStart = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            Geometry(w);  // clamp sx/sy first
            w->dragSx = w->sx;
            w->dragSy = w->sy;
            return 0;
        case WM_MOUSEMOVE:
            if (w->magnifying) {
                MagnifyAt(w, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
                return 0;
            }
            {
                const bool hot = OnCloseButton(w, GET_X_LPARAM(lp), GET_Y_LPARAM(lp)) && !w->dragging;
                if (hot != w->closeHot) {
                    w->closeHot = hot;
                    InvalidateCloseButton(w);
                }
                if (hot) {  // told when the mouse leaves the window (the "×" is drawn lighter again)
                    TRACKMOUSEEVENT tme = {sizeof tme, TME_LEAVE, hwnd, 0};
                    TrackMouseEvent(&tme);
                }
            }
            if (w->dragging) {
                SetCursor(LoadCursor(nullptr, IDC_SIZEALL));
                const double ox = w->sx, oy = w->sy;
                w->sx = w->dragSx - (GET_X_LPARAM(lp) - w->dragStart.x);
                w->sy = w->dragSy - (GET_Y_LPARAM(lp) - w->dragStart.y);
                Geometry(w);  // (clamped: at the edge, or an image that fits, nothing moves and nothing is drawn)
                if (w->sx != ox || w->sy != oy) InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_MBUTTONUP:
            if (w->magnifying) {
                EndMagnify(w, true);  // back to the view before
                return 0;
            }
            [[fallthrough]];
        case WM_LBUTTONUP:
            if (msg == WM_LBUTTONUP && w->closePressed) {
                w->closePressed = false;
                ReleaseCapture();
                if (OnCloseButton(w, GET_X_LPARAM(lp), GET_Y_LPARAM(lp))) {
                    DestroyWindow(hwnd);  // (w is gone from here on)
                    return 0;
                }
                InvalidateCloseButton(w);
                return 0;
            }
            if (w->dragging) {
                w->dragging = false;
                ReleaseCapture();
            }
            return 0;
        case WM_MOUSELEAVE:
            if (w->closeHot) {
                w->closeHot = false;
                InvalidateCloseButton(w);
            }
            return 0;
        case WM_CAPTURECHANGED:
            if (w->closePressed) {
                w->closePressed = false;
                InvalidateCloseButton(w);
            }
            w->dragging = false;
            if (w->magnifying && (HWND)lp != hwnd) EndMagnify(w, true);  // e.g. Alt+Tab while held
            return 0;
        case WM_LBUTTONDBLCLK:
            if (OnCloseButton(w, GET_X_LPARAM(lp), GET_Y_LPARAM(lp))) return 0;  // (the first click closes the window)
            if (w->anim) {  // animated GIF: pause / play
                ToggleAnim(w);
                return 0;
            }
            if (w->fit) ZoomTo(w, 1.0, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            else SetFit(w);
            return 0;
        case WM_CONTEXTMENU: {
            POINT pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            if (pt.x == -1 && pt.y == -1) {
                pt = {0, 0};
                ClientToScreen(hwnd, &pt);
            }
            ShowContextMenu(w, pt);
            return 0;
        }
        case WM_INITMENUPOPUP:
            UpdateMenuChecks((HMENU)wp);
            return 0;
        case WM_COMMAND:
            if (Command(w, LOWORD(wp))) return 0;
            if (HandleCommonCommand(hwnd, LOWORD(wp))) return 0;
            break;
        case WM_DROPFILES:
            HandleDropFiles(hwnd, (HDROP)wp, false);
            return 0;
        case WM_DISPLAYCHANGE:  // a display was added / removed / moved or its resolution changed:
            SetTimer(hwnd, kDisplayTimer, 500, nullptr);  // checked once the changes (often several) are over
            break;
        case WM_TIMER:
            if (wp == kAnimTimer && w) {
                AnimTick(w);
                return 0;
            }
            if (wp == kDisplayTimer && w) {
                KillTimer(hwnd, kDisplayTimer);
                if (w->fullscreen) {  // full screen again on the display the window is on now
                    MONITORINFO mi = {sizeof mi};
                    if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &mi))
                        SetWindowPos(hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_NOOWNERZORDER | SWP_NOACTIVATE);
                    w->scaled.reset();
                    InvalidateRect(hwnd, nullptr, FALSE);
                } else {
                    KeepOnDisplays(hwnd);  // no longer on any display: back onto one
                }
                return 0;
            }
            break;
        case WM_DESTROY: {  // results that arrive from now on are released by the loading thread itself
            std::lock_guard<std::mutex> lk(w->sink->m);
            w->sink->hwnd = nullptr;
            for (LoadResult* r : w->sink->q) delete r;
            w->sink->q.clear();
            KillTimer(hwnd, kAnimTimer);
            w->anim.reset();
            return 0;
        }
        case WM_NCDESTROY:
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            if (w && w->msgFont) DeleteObject(w->msgFont);
            delete w;
            AppWindowDestroyed(hwnd);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void RegisterImageClass() {
    WNDCLASSEXW wc = {sizeof wc};
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = ImageProc;
    wc.hInstance = g_hInst;
    wc.hIcon = g_appIcon;
    wc.hIconSm = g_appIconSm;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = kImageClass;
    RegisterClassExW(&wc);
}

// Image windows are per-monitor DPI aware (Windows 10 1703+): on a display whose scaling differs
// from the main one, images are drawn with the display's own pixels instead of being stretched by
// Windows (100% = one image pixel per screen pixel on every display). The rest stays system aware.
typedef HANDLE(WINAPI* PFN_SetThreadDpiAwarenessContext)(HANDLE);
static HANDLE SetThreadDpiContext(HANDLE ctx) {
    static auto fn = (PFN_SetThreadDpiAwarenessContext)GetProcAddress(GetModuleHandleW(L"user32.dll"),
                                                                        "SetThreadDpiAwarenessContext");
    return fn ? fn(ctx) : nullptr;
}
static const HANDLE kDpiPerMonitorV2 = (HANDLE)(LONG_PTR)-4;  // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2

HWND OpenImageWindow(const CollectionPtr& coll, int index, const std::vector<int>* skip) {
    if (!coll || index < 0 || index >= (int)coll->items.size()) return nullptr;
    HANDLE oldCtx = SetThreadDpiContext(kDpiPerMonitorV2);
    HWND h = CreateWindowExW(WS_EX_ACCEPTFILES, kImageClass, APP_NAME, WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
                             CW_USEDEFAULT, DpiScale(800), DpiScale(600), nullptr, nullptr, g_hInst, nullptr);
    if (h) PlaceNewWindow(h, nullptr);  // on the display under the mouse (where the image was opened)
    if (oldCtx) SetThreadDpiContext(oldCtx);
    if (!h) return nullptr;
    ImageWin* w = GetWin(h);
    w->coll = coll;
    w->animSetting = g_settings.gifAnimation;
    if (skip) w->failed.insert(skip->begin(), skip->end());
    if (MarksReadable(*coll)) {  // bookmarks of the folder / archive (its .spz)
        w->marksPath = ThumbCachePath(*coll);
        w->marks = AcquireMarks(w->marksPath);
        w->marksWritable = MarksWritable(*coll);
    }
    {
        std::lock_guard<std::mutex> lk(w->sink->m);
        w->sink->hwnd = h;
    }
    ThemeApplyWindow(h);
    ShowWindow(h, SW_SHOW);
    Go(w, index, 1, false);
    SetForegroundWindow(h);
    return h;
}
