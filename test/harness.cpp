// Console test harness for spiviewer64 core (runs under Wine)
#include "../viewer/app.h"
#include <stdio.h>
HINSTANCE g_hInst; HFONT g_uiFont; HICON g_appIcon;
static int fails = 0;
#define CHECK(c, ...) do { if (c) { printf("  OK   "); } else { printf("  FAIL "); fails++; } printf(__VA_ARGS__); printf("\n"); } while (0)
static std::string N(const std::wstring& w) { return WToU8(w); }
static uint32_t Px(const ImagePtr& im, int x, int y) { return im->px[(size_t)y * im->w + x] & 0xFFFFFF; }
static bool Near(uint32_t a, uint32_t b, int tol) {
    for (int s = 0; s < 24; s += 8) if (abs((int)((a >> s) & 255) - (int)((b >> s) & 255)) > tol) return false;
    return true;
}
int wmain(int argc, wchar_t** argv) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::wstring base = argv[1];
    std::wstring pics = base + L"\\pics", plugins = base + L"\\plugins";
    InitWicExtensions();
    std::wstring err;
    printf("[1] plugin host start\n");
    bool ok = g_spi.Start(plugins, &err);
    CHECK(ok, "Start: %s", N(err).c_str());
    auto pl = g_spi.Plugins();
    CHECK(pl.size() == 2, "plugins loaded = %zu", pl.size());
    for (auto& p : pl) printf("       %s type=%u desc=%s exts=%zu\n", N(p.file).c_str(), p.type, N(p.desc).c_str(), p.exts.size());
    CHECK(IsImageExt(L"tst") && IsArchiveExt(L"tarc") && IsWicExt(L"png") && IsWicExt(L"jpg"), "extension sets");

    printf("[2] folder collection\n");
    auto c = BuildFolderCollection(pics, &err);
    CHECK(c != nullptr, "BuildFolderCollection");
    for (auto& it : c->items) printf("       kind=%d %s\n", (int)it.kind, N(it.name).c_str());

    auto find = [&](const wchar_t* name) -> Item { for (auto& it : c->items) if (it.name == name) return it; return Item(); };
    printf("[3] WIC decode\n");
    ImagePtr im = LoadItemImage(find(L"photo_01.png"), RGB(0, 0, 0), &err);
    CHECK(im && im->w == 4000 && im->h == 4000, "png 4000x4000");
    if (im) {
        CHECK(Near(Px(im, 10, 10), 0x000000, 2), "transparent area composited on bg: %06X", Px(im, 10, 10));
        CHECK(Near(Px(im, 2000, 2000), 0xFAC800, 2), "ellipse color: %06X", Px(im, 2000, 2000));
        CHECK(Near(Px(im, 10, 3990), 0x1E78C8, 2), "base color: %06X", Px(im, 10, 3990));
    }
    im = LoadItemImage(find(L"photo_02.jpg"), 0, &err);
    CHECK(im && im->w == 4000 && im->h == 3000, "jpg 4000x3000");
    if (im) CHECK(Near(Px(im, 100, 100), 0xC81E1E, 12) && Near(Px(im, 3900, 100), 0x0AB45A, 12), "jpg colors %06X %06X", Px(im,100,100), Px(im,3900,100));
    im = LoadItemImage(find(L"日本語の名前_10.jpg"), 0, &err);
    CHECK(im && im->w == 4000, "japanese filename jpg");

    printf("[4] SPI decode via 32-bit host\n");
    im = LoadItemImage(find(L"plugin_img_3.tst"), 0, &err);
    CHECK(im && im->w == 300 && im->h == 200, "tst 300x200 %s", N(err).c_str());
    if (im) {
        // expected pixel (x,y) = R x*255/299, G y*255/199, B 128  -> stored BGRX = 0xRRGGBB
        CHECK(Px(im, 0, 0) == 0x000080, "top-left %06X (orientation)", Px(im, 0, 0));
        CHECK(Px(im, 299, 0) == 0xFF0080, "top-right %06X", Px(im, 299, 0));
        CHECK(Px(im, 0, 199) == 0x00FF80, "bottom-left %06X", Px(im, 0, 199));
        CHECK((im->px[0] >> 24) == 0xFF, "alpha opaque");
    }
    Item uni;
    for (auto& it : c->items) if (it.name.find(L"€") != std::wstring::npos) uni = it;
    im = LoadItemImage(uni, 0, &err);
    CHECK(im && im->w == 50 && im->h == 40, "non-CP932 filename via spi: %s", N(err).c_str());

    printf("[5] crash recovery\n");
    im = LoadItemImage(find(L"crash.tst"), 0, &err);
    CHECK(!im, "crashing plugin reported as error: %s", N(err).c_str());
    im = LoadItemImage(find(L"plugin_img_3.tst"), 0, &err);
    CHECK(im && im->w == 300, "host restarted automatically afterwards");

    printf("[6] archive\n");
    auto a = BuildArchiveCollection(pics + L"\\comic.tarc", &err);
    CHECK(a != nullptr, "BuildArchiveCollection %s", N(err).c_str());
    if (a) {
        for (auto& it : a->items) printf("       %s pos=%u size=%llu\n", N(it.name).c_str(), it.pos, (unsigned long long)it.size);
        CHECK(a->items.size() == 4, "4 image entries (txt excluded)");
        CHECK(a->items.size() == 4 && a->items[0].name == L"book\\page1.tst" && a->items[1].name == L"book\\page2.jpg" &&
              a->items[2].name == L"book\\page10.png", "natural sort order");
        uint32_t expect[] = {0, 0x00FF00, 0xFF0000, 0x0000FF};
        for (size_t i = 0; i < a->items.size(); i++) {
            ImagePtr e = LoadItemImage(a->items[i], 0, &err);
            CHECK(e != nullptr, "entry %s -> %dx%d %s", N(a->items[i].name).c_str(), e ? e->w : 0, e ? e->h : 0, N(err).c_str());
            if (e && i > 0) CHECK(Near(Px(e, 5, 5), expect[i], 8), "  color %06X", Px(e, 5, 5));
            ImagePtr t = LoadItemThumb(a->items[i], 160, 0, &err);
            CHECK(t && (std::max(t->w, t->h) == 160 || (e && t->w == e->w)), "  thumb %dx%d", t ? t->w : 0, t ? t->h : 0);
        }
    }

    printf("[7] thumbnails / scaling / DIB\n");
    ImagePtr t = LoadItemThumb(find(L"photo_02.jpg"), 160, 0, &err);
    CHECK(t && t->w == 160 && t->h == 120, "jpg thumb %dx%d", t ? t->w : 0, t ? t->h : 0);
    t = LoadItemThumb(find(L"plugin_img_3.tst"), 160, 0, &err);
    CHECK(t && t->w == 160 && t->h == 107, "spi thumb %dx%d", t ? t->w : 0, t ? t->h : 0);
    im = LoadItemImage(find(L"photo_01.png"), 0, &err);
    ImagePtr d = MakeDibImage(im);
    CHECK(d && d->dib && memcmp(d->px, im->px, im->Bytes()) == 0, "DIB copy");
    ImagePtr s = ScaleImage(*im, 1000, 1000);
    CHECK(s && s->w == 1000 && Near(Px(s, 500, 500), 0xFAC800, 3), "ScaleImage %06X", s ? Px(s, 500, 500) : 0);

    printf("[9] sorting\n");
    {
        auto names = [](const CollectionPtr& c) { std::wstring r; for (auto& it : c->items) { if (!r.empty()) r += L","; r += it.name; } return r; };
        auto f = BuildFolderCollection(pics, &err);
        bool hasArcSpz = false, hasFolderSpz = false;
        for (auto& it : f->items) { if (it.name == L"comic.tarc.spz") hasArcSpz = true; if (it.name == L"_thumbnail.spz") hasFolderSpz = true; }
        CHECK(hasArcSpz && !hasFolderSpz, "archive .spz listed, _thumbnail.spz hidden");
        // the sort checks below ignore the cache files
        f->items.erase(std::remove_if(f->items.begin(), f->items.end(), [](const Item& it) { return ExtOf(it.name) == L"spz"; }), f->items.end());
        SortCollection(*f, SORT_TIME, false);
        printf("       time asc : %s\n", N(names(f)).c_str());
        CHECK(f->items[0].name == L"subfolder" && f->items[1].name == L"plugin_img_3.tst" && f->items[2].name == L"crash.tst" &&
              f->items.back().name == L"comic.tarc", "folder by time ascending (folders first)");
        SortCollection(*f, SORT_TIME, true);
        printf("       time desc: %s\n", N(names(f)).c_str());
        CHECK(f->items[0].name == L"subfolder" && f->items[1].name == L"comic.tarc" && f->items.back().name == L"plugin_img_3.tst",
              "folder by time descending");
        SortCollection(*f, SORT_NAME, true);
        printf("       name desc: %s\n", N(names(f)).c_str());
        CHECK(f->items[1].name == L"日本語の名前_10.jpg" || f->items[1].name.find(L"ユニコード") == 0, "folder by name descending");
        auto a = BuildArchiveCollection(pics + L"\\comic.tarc", &err);
        SortCollection(*a, SORT_TIME, false);
        printf("       arc time asc: %s\n", N(names(a)).c_str());
        CHECK(a->items.size() == 4 && a->items[0].name == L"book\\ページ3.png" && a->items[3].name == L"book\\page10.png",
              "archive entries by plug-in timestamp");
    }

    printf("[10] built-in ZIP / RAR (no plug-in)\n");
    {
        std::wstring arcs = base + L"\\arcs\\";
        CHECK(IsArchiveExt(L"zip") && IsArchiveExt(L"rar") && IsArchiveExt(L"cbz") && IsArchiveExt(L"cbr"), "zip/rar/cbz/cbr are archives");
        auto names = [](const CollectionPtr& c) { std::wstring r; for (auto& it : c->items) { if (!r.empty()) r += L","; r += it.name; } return r; };
        const wchar_t* files[] = {L"book.zip", L"book5.rar"};
        for (const wchar_t* fn : files) {
            std::wstring e2;
            auto c = BuildArchiveCollection(arcs + fn, &e2);
            CHECK(c && c->items.size() == 5, "%s: 5 images listed %s", N(fn).c_str(), N(e2).c_str());
            if (!c) continue;
            printf("       %s\n", N(names(c)).c_str());
            CHECK(c->items[0].nativeArc && c->items[0].name == L"01.jpg" && c->items[2].name == L"10.jpg" &&
                  c->items[3].name == L"sub\\03.jpg" && c->items[4].name == L"日本語_04.png", "names / order / built-in reader");
            uint32_t expect[] = {0xFF0000, 0x00FF00, 0x0000FF, 0xFFFF00, 0xFF00FF};
            for (size_t i = 0; i < c->items.size(); i++) {
                ImagePtr im = LoadItemImage(c->items[i], 0, &e2);
                CHECK(im && im->w == 800 && Near(Px(im, 10, 10), expect[i], 10), "  %s %06X %s", N(c->items[i].name).c_str(), im ? Px(im, 10, 10) : 0, N(e2).c_str());
            }
        }
        std::wstring e3;
        auto sj = BuildArchiveCollection(arcs + L"sjis.zip", &e3);
        CHECK(sj && sj->items.size() == 2 && sj->items[0].name == L"ページ1.jpg", "Shift_JIS names without UTF-8 flag: %s", sj ? N(names(sj)).c_str() : N(e3).c_str());
        if (sj) { ImagePtr im = LoadItemImage(sj->items[1], 0, &e3); CHECK(im && Near(Px(im, 5, 5), 0x808080, 10), "stored (method 0) entry"); }
        auto lk = BuildArchiveCollection(arcs + L"locked.rar", &e3);
        if (lk && !lk->items.empty()) {
            ImagePtr im = LoadItemImage(lk->items[0], 0, &e3);
            CHECK(!im, "password RAR reported: %s", N(e3).c_str());
        } else {
            CHECK(true, "password RAR rejected at listing: %s", N(e3).c_str());
        }
        auto so = BuildArchiveCollection(arcs + L"solid40.rar", &e3);
        CHECK(so && so->items.size() == 40, "solid RAR: 40 entries");
        if (so) {
            DWORD t0 = GetTickCount();
            int okc = 0;
            for (auto& it : so->items) { std::vector<uint8_t> d; if (NativeArchiveGet(it.archive, it.pos, d, &e3) && d.size() == it.size) okc++; }
            DWORD t1 = GetTickCount();
            CHECK(okc == 40, "solid RAR: all 40 extracted in order (%lu ms)", t1 - t0);
            int okr = 0;
            for (int i = 39; i >= 30; i--) { std::vector<uint8_t> d; if (NativeArchiveGet(so->items[i].archive, so->items[i].pos, d, &e3) && d.size() == so->items[i].size) okr++; }
            CHECK(okr == 10, "solid RAR: backwards access (%lu ms for 10)", GetTickCount() - t1);
            // the file is kept open while it is being read, and closed after a few idle seconds
            // (then it can be renamed / deleted in Explorer while spiviewer64 runs)
            const std::wstring rar = arcs + L"solid40.rar", moved = arcs + L"solid40_moved.rar";
            std::vector<uint8_t> d;
            NativeArchiveGet(so->items[0].archive, so->items[0].pos, d, &e3);
            const bool busy = !MoveFileW(rar.c_str(), moved.c_str());
            if (!busy) MoveFileW(moved.c_str(), rar.c_str());
            Sleep(7000);
            const bool freed = MoveFileW(rar.c_str(), moved.c_str()) != FALSE;
            if (freed) MoveFileW(moved.c_str(), rar.c_str());
            std::vector<uint8_t> d2;
            const bool again = NativeArchiveGet(so->items[5].archive, so->items[5].pos, d2, &e3) && d2.size() == so->items[5].size;
            CHECK(busy && freed && again, "RAR: open while in use, closed when idle (renamable), read again afterwards");
            // a ZIP too: kept open while in use (opened sharing delete), closed after a few idle seconds
            const std::wstring zip = arcs + L"book.zip";
            auto zc = BuildArchiveCollection(zip, &e3);
            std::vector<uint8_t> zd;
            if (zc) NativeArchiveGet(zip, zc->items[0].pos, zd, &e3);
            auto exclusive = [&]() {
                HANDLE x = CreateFileW(zip.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
                if (x == INVALID_HANDLE_VALUE) return false;
                CloseHandle(x);
                return true;
            };
            const bool zbusy = !exclusive();
            Sleep(7000);
            const bool zfreed = exclusive();
            std::vector<uint8_t> zd2;
            const bool zagain = zc && NativeArchiveGet(zip, zc->items[0].pos, zd2, &e3) && zd2 == zd && !zd.empty();
            CHECK(zc && zbusy && zfreed && zagain, "ZIP: open while in use, closed when idle, read again afterwards (%d %d %d)", (int)zbusy, (int)zfreed, (int)zagain);
        }
    }

    printf("[11] built-in LZH (no plug-in)\n");
    {
        auto readFile = [](const std::wstring& p, std::vector<uint8_t>& out) {
            HANDLE f = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            if (f == INVALID_HANDLE_VALUE) return false;
            LARGE_INTEGER sz; GetFileSizeEx(f, &sz); out.resize((size_t)sz.QuadPart);
            DWORD got = 0; BOOL ok = ReadFile(f, out.data(), (DWORD)out.size(), &got, nullptr); CloseHandle(f);
            return ok && got == out.size();
        };
        std::wstring arcs = base + L"\\arcs\\", src = base + L"\\lzsrc\\";
        CHECK(IsArchiveExt(L"lzh") && IsArchiveExt(L"lha"), "lzh/lha are archives");
        const wchar_t* files[] = {L"t_lh5_lv0.lzh", L"t_lh5_lv1.lzh", L"t_lh5_lv2.lzh", L"t_lh6_lv0.lzh", L"t_lh6_lv1.lzh",
                                  L"t_lh6_lv2.lzh", L"t_lh7_lv0.lzh", L"t_lh7_lv1.lzh", L"t_lh7_lv2.lzh", L"t_lh0_lv2.lzh"};
        for (const wchar_t* fn : files) {
            std::vector<ArcEntry> ents;
            std::wstring e2;
            bool ok = NativeArchiveList(arcs + fn, ents, &e2);
            int same = 0;
            DWORD t0 = GetTickCount();
            for (auto& en : ents) {
                std::vector<uint8_t> a, b;
                if (NativeArchiveGet(arcs + fn, en.pos, a, &e2) && readFile(src + en.name, b) && a == b) same++;
                else printf("       mismatch: %s %s\n", N(en.name).c_str(), N(e2).c_str());
            }
            bool names = false;
            for (auto& en : ents) if (en.name == L"日本語05.jpg") names = true;
            CHECK(ok && ents.size() == 5 && same == 5 && names, "%s: %zu entries, %d identical to originals (%lu ms)", N(fn).c_str(), ents.size(), same, GetTickCount() - t0);
        }
        auto c = BuildArchiveCollection(arcs + L"t_lh7_lv1.lzh", &err);
        CHECK(c && c->items.size() == 5 && c->items[0].nativeArc, "collection from LZH");
        if (c) {
            int okc = 0;
            for (auto& it : c->items) { ImagePtr im = LoadItemImage(it, 0, &err); if (im && im->w > 0) okc++; }
            CHECK(okc == 5, "all 5 images decoded (jpg/png/bmp)");
            auto names = [](const CollectionPtr& cc) { std::wstring r; for (auto& it : cc->items) { if (!r.empty()) r += L","; r += it.name; } return r; };
            printf("       %s\n", N(names(c)).c_str());
        }
    }

    printf("[12] [Display] OtherFiles (files of unknown types, e.g. .sue / .sue2)\n");
    {
        auto count = [&](bool show, int* others) {
            g_settings.showOtherFiles = show;
            auto c = BuildFolderCollection(pics, &err);
            int n = 0;
            *others = 0;
            for (auto& it : c->items) {
                if (ExtOf(it.name) == L"sue" || ExtOf(it.name) == L"sue2") n += (it.kind == ItemKind::Other) ? 1 : 100;
                if (it.kind == ItemKind::Other) (*others)++;
            }
            return n;
        };
        int o1 = 0, o2 = 0;
        CHECK(count(false, &o1) == 0 && o1 == 0, "Hide (default): not listed");
        CHECK(count(true, &o2) == 2 && o2 >= 2, "Show: .sue / .sue2 and other unknown files listed as non-openable items (%d)", o2);
        g_settings.showOtherFiles = false;
    }

    printf("[13] memory limit\n");
    {
        uint64_t base0 = ImageMemoryUsed();
        g_settings.memLimitMB = (uint32_t)((base0 + (1 << 20) - 1) >> 20) + 200;  // 200 MB above current use: 3 x 64 MB fit
        std::vector<ImagePtr> held;
        std::wstring lastErr;
        for (int i = 0; i < 5; i++) {
            std::wstring e2;
            ImagePtr im = LoadItemImage(find(L"photo_01.png"), 0, &e2);
            if (im) held.push_back(im); else lastErr = e2;
        }
        printf("       held %zu images, accounted %llu MB\n", held.size(), (unsigned long long)(ImageMemoryUsed() >> 20));
        CHECK(held.size() == 3, "only images within the 200 MB limit are loaded");
        CHECK(lastErr.find(L"使用メモリの上限") != std::wstring::npos, "limit reported: %s", N(lastErr.substr(0, 40)).c_str());
        held.clear();
        CHECK(ImageMemoryUsed() == base0, "memory accounting returns to the start value after release");
        std::wstring e3;
        ImagePtr t = LoadItemImage(find(L"plugin_img_3.tst"), 0, &e3);
        held.push_back(LoadItemImage(find(L"photo_01.png"), 0, &e3));
        held.push_back(LoadItemImage(find(L"photo_01.png"), 0, &e3));
        held.push_back(LoadItemImage(find(L"photo_01.png"), 0, &e3));
        ImagePtr t2 = LoadItemImage(find(L"plugin_img_3.tst"), 0, &e3);  // via the 32-bit host, near the limit
        CHECK(t2 != nullptr, "small plug-in image still fits");
        ImagePtr big = LoadItemImage(find(L"photo_01.png"), 0, &e3);
        CHECK(!big, "over the limit refused");
        ImagePtr t3 = LoadItemImage(find(L"plugin_img_3.tst"), 0, &e3);
        CHECK(t3 != nullptr, "plug-in host still works after a refusal");
        held.clear();
        g_settings.memLimitMB = 0;
    }

    printf("[14] INI (hand-edited [Display]), file encodings, temporary failures, solid RAR order\n");
    {
        const std::wstring ini = JoinPath(ExeDir(), L"spiviewer64.ini");
        auto writeRaw = [&](const std::string& bytes) {
            HANDLE f = CreateFileW(ini.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
            DWORD put = 0;
            WriteFile(f, bytes.data(), (DWORD)bytes.size(), &put, nullptr);
            CloseHandle(f);
        };
        auto readText = [&]() {
            HANDLE f = CreateFileW(ini.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            std::string b(1 << 16, '\0');
            DWORD got = 0;
            ReadFile(f, &b[0], (DWORD)b.size(), &got, nullptr);
            CloseHandle(f);
            b.resize(got);
            bool bom = b.size() >= 2 && (uint8_t)b[0] == 0xFF && (uint8_t)b[1] == 0xFE;
            std::wstring w = bom ? std::wstring((const wchar_t*)(b.data() + 2), (b.size() - 2) / 2) : std::wstring();
            return std::make_pair(bom, w);
        };
        const Settings saved = g_settings;
        DeleteFileW(ini.c_str());
        g_settings.Load();
        auto t = readText();
        CHECK(t.first && t.second.find(L"[Display]") != std::wstring::npos && t.second.find(L"ThumbSize=80") != std::wstring::npos &&
                  t.second.find(L"Theme=2") != std::wstring::npos && t.second.find(L"LimitMB=") != std::wstring::npos &&
                  t.second.find(L"FolderColor=Blue") != std::wstring::npos && t.second.find(L"ArchiveColor=Kraft") != std::wstring::npos &&
                  t.second.find(L"SpzColor=Teal") != std::wstring::npos,
              "new INI: [Display] ThumbSize=80 / Theme=2 / FolderColor=Blue / ArchiveColor=Kraft / SpzColor=Teal and [Memory] (UTF-16)");
        CHECK(g_settings.thumbSizeIni == 80 && g_settings.thumbSize == DpiScale(80) && g_settings.themeMode == THEME_DARK &&
                  g_settings.folderColor == ICON_COLOR_BLUE,
              "defaults: thumbnail 80 px, dark theme, light blue folders");
        g_settings.Save();
        t = readText();
        CHECK(t.second.find(L"[Display]") == t.second.rfind(L"[Display]") && t.second.find(L"ThumbSize=80") != std::wstring::npos,
              "Save() does not touch [Display] and no section is duplicated");

        // Saved by a text editor as UTF-8 (no BOM), with Japanese text
        writeRaw("[Catalog]\r\nThumbSize=160\r\nLastDir=Z:\\\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\\\xE3\x83\x95\xE3\x82\xA9\xE3\x83\xAB\xE3\x83\x80\r\n"
                 "[View]\r\nTheme=0\r\n[Display]\r\n; \xE3\x82\xB3\xE3\x83\xA1\xE3\x83\xB3\xE3\x83\x88\r\nThumbSize=120px\r\nTheme=1\r\n[Memory]\r\nLimitMB=4096\r\n");
        g_settings.Load();
        CHECK(g_settings.lastDir == L"Z:\\日本語\\フォルダ", "UTF-8 INI (no BOM) read correctly: %s", N(g_settings.lastDir).c_str());
        CHECK(g_settings.thumbSizeIni == 120 && g_settings.themeMode == THEME_LIGHT && g_settings.memLimitMB == 4096,
              "hand-edited values: ThumbSize=120px -> %d, Theme=1 -> %d, LimitMB %u", g_settings.thumbSizeIni, g_settings.themeMode, g_settings.memLimitMB);
        t = readText();
        CHECK(t.first && t.second.find(L"; コメント") != std::wstring::npos, "converted to UTF-16 once, comments kept");

        // UTF-8 with BOM, out-of-range and emptied values
        writeRaw("\xEF\xBB\xBF[Display]\r\nThumbSize=9999\r\nTheme=7\r\n[Memory]\r\nLimitMB=1024\r\n");
        g_settings.Load();
        CHECK(g_settings.thumbSizeIni == 512 && g_settings.themeMode == THEME_DARK, "out of range: ThumbSize 9999 -> %d, Theme 7 -> %d",
              g_settings.thumbSizeIni, g_settings.themeMode);
        writeRaw("[Display]\r\nThumbSize=\r\n[Memory]\r\nLimitMB=1024\r\n");
        g_settings.Load();
        t = readText();
        CHECK(g_settings.thumbSizeIni == 80 && t.second.find(L"ThumbSize=\r\n") != std::wstring::npos &&
                  t.second.find(L"ThumbSize=80") == std::wstring::npos && t.second.find(L"Theme=") == std::wstring::npos &&
                  t.second.find(L"[Display]") == t.second.rfind(L"[Display]"),
              "existing INI: an emptied value means its initial value; nothing is written back or added");
        // an existing INI is not extended: [Display] without FolderColor -> the default, nothing written
        writeRaw("[Display]\r\nThumbSize=100\r\nTheme=1\r\n[Memory]\r\nLimitMB=2048\r\n");
        g_settings.Load();
        t = readText();
        CHECK(g_settings.folderColor == ICON_COLOR_BLUE && g_settings.thumbSizeIni == 100 && g_settings.themeMode == THEME_LIGHT &&
                  t.second.find(L"FolderColor") == std::wstring::npos && t.second.find(L"[Watch]") == std::wstring::npos &&
                  t.second.find(L"[Cache]") == std::wstring::npos && t.second.find(L"[Plugin]") == std::wstring::npos &&
                  t.second.find(L"ThumbSize=100") != std::wstring::npos,
              "existing INI without FolderColor / [Watch] / [Cache] / [Plugin]: defaults used, no keys or sections added");
        // color names (case does not matter); archive / .spz take the 10 patterns only
        writeRaw("[Display]\r\nFolderColor=kraft\r\nArchiveColor=NAVY\r\nSpzColor=Pink\r\n");
        g_settings.Load();
        bool names = g_settings.folderColor == ICON_COLOR_KRAFT && g_settings.archiveColor == ICON_COLOR_NAVY && g_settings.spzColor == ICON_COLOR_PINK;
        writeRaw("[Display]\r\nFolderColor=2\r\nArchiveColor=White\r\nSpzColor=grey\r\n");
        g_settings.Load();
        bool whiteGray = g_settings.folderColor == ICON_COLOR_BLUE && g_settings.archiveColor == ICON_COLOR_WHITE &&
                         g_settings.spzColor == ICON_COLOR_GRAY;
        writeRaw("[Display]\r\nFolderColor=Rainbow\r\nArchiveColor=Yellow\r\nSpzColor=?\r\n");
        g_settings.Load();
        CHECK(names && whiteGray && g_settings.folderColor == ICON_COLOR_BLUE && g_settings.archiveColor == ICON_COLOR_KRAFT &&
                  g_settings.spzColor == ICON_COLOR_TEAL,
              "colors by name (White / Gray / Grey for all three; numbers are not names); unknown names -> Blue / Kraft / Teal");

        // [Watch] AutoRefresh / DelayMs
        DeleteFileW(ini.c_str());  // a new INI
        g_settings.Load();
        t = readText();
        bool watchDefault = g_settings.autoRefresh && g_settings.refreshDelayMs == 1000 &&
                            t.second.find(L"[Watch]") != std::wstring::npos && t.second.find(L"AutoRefresh=1") != std::wstring::npos &&
                            t.second.find(L"DelayMs=1000") != std::wstring::npos;
        writeRaw("[Watch]\r\nAutoRefresh=0\r\nDelayMs=50\r\n");
        g_settings.Load();
        bool watchSet = !g_settings.autoRefresh && g_settings.refreshDelayMs == 200;
        writeRaw("[Watch]\r\nDelayMs=99999\r\nAutoRefresh=\r\n");
        g_settings.Load();
        t = readText();
        CHECK(watchDefault && watchSet && g_settings.autoRefresh && g_settings.refreshDelayMs == 10000 &&
                  t.second.find(L"AutoRefresh=\r\n") != std::wstring::npos,
              "[Watch]: written with explanations into a new INI; AutoRefresh=0 / DelayMs limited to 200..10000; emptied = initial value");

        // [Plugin] Dir (hand-edited): blank / missing folder / relative -> resolved against the exe folder
        const std::wstring exe = StripSlash(ExeDir());
        // a .spi in the exe folder for this check (copied there for the test when there is none)
        const std::wstring exeSpi = JoinPath(exe, L"timg.spi");
        const bool copiedSpi = !FileExists(exeSpi) && CopyFileW((plugins + L"\\timg.spi").c_str(), exeSpi.c_str(), TRUE);
        writeRaw("[Plugin]\r\nDir=\r\n");
        g_settings.Load();
        t = readText();
        CHECK(_wcsicmp(g_settings.pluginDir.c_str(), exe.c_str()) == 0 && PluginDirHasSpi(g_settings.pluginDir) &&
                  t.second.find(L"Dir=\r\n") != std::wstring::npos,
              "blank Dir -> exe folder (%s), value stays blank", N(g_settings.pluginDir).c_str());
        writeRaw("[Plugin]\r\nDir=Q:\\NoSuchFolder\\spi\r\n");
        g_settings.Load();
        CHECK(_wcsicmp(g_settings.pluginDir.c_str(), exe.c_str()) == 0 && g_settings.pluginDirIni == L"Q:\\NoSuchFolder\\spi",
              "folder of another PC that does not exist here -> exe folder");
        writeRaw("[Plugin]\r\nDir=\"data\\plugins\"\r\n");
        g_settings.Load();
        CHECK(_wcsicmp(g_settings.pluginDir.c_str(), (exe + L"\\data\\plugins").c_str()) == 0,
              "relative Dir in quotes -> below the exe folder: %s", N(g_settings.pluginDir).c_str());
        g_settings.Save();
        t = readText();
        CHECK(t.second.find(L"Dir=\"data\\plugins\"") != std::wstring::npos, "Save() keeps the hand-written Dir as it is");
        if (copiedSpi) DeleteFileW(exeSpi.c_str());

        // [Catalog] WindowX / WindowY
        writeRaw("[Catalog]\r\nWindowX=-1500\r\nWindowY=40\r\n");
        g_settings.Load();
        bool posOk = g_settings.catalogPos && g_settings.catalogX == -1500 && g_settings.catalogY == 40;
        writeRaw("[Catalog]\r\nWindowWidth=800\r\n");
        g_settings.Load();
        CHECK(posOk && !g_settings.catalogPos, "window position read (negative values too); none recorded -> Windows decides");
        DeleteFileW(ini.c_str());
        g_settings = saved;

        // Plug-in host unavailable: a temporary failure (the file must not be marked as broken)
        std::wstring e2;
        const std::wstring host = JoinPath(ExeDir(), L"spihost32.exe"), hidden = host + L".off";
        g_spi.Stop();
        MoveFileW(host.c_str(), hidden.c_str());
        ImagePtr tm = LoadItemThumb(find(L"plugin_img_3.tst"), 80, 0, &e2);
        CHECK(!tm && TemporaryFailure(), "host missing -> temporary failure: %s", N(e2).c_str());
        MoveFileW(hidden.c_str(), host.c_str());
        tm = LoadItemThumb(find(L"plugin_img_3.tst"), 80, 0, &e2);
        CHECK(tm && !TemporaryFailure(), "host back -> decoded again");
        tm = LoadItemThumb(find(L"crash.tst"), 80, 0, &e2);
        CHECK(!tm && !TemporaryFailure(), "plug-in crash on a file -> that file is broken (not temporary)");
        Item bad;
        bad.kind = ItemKind::Image;
        bad.path = base + L"\\skip\\bad.jpg";
        bad.name = L"bad.jpg";
        tm = LoadItemThumb(bad, 80, 0, &e2);
        CHECK(!tm && !TemporaryFailure(), "broken JPEG -> broken (not temporary)");

        std::wstring arcs = base + L"\\arcs\\";
        auto so = BuildArchiveCollection(arcs + L"solid40.rar", &e2);
        if (so) {
            // order of 3 parallel thumbnail workers: neighbours requested slightly out of order
            std::vector<uint8_t> ref[40];
            for (int i = 0; i < 40; i++) NativeArchiveGet(so->items[i].archive, so->items[i].pos, ref[i], &e2);
            const int order[] = {2, 0, 1, 5, 3, 4, 8, 6, 7, 11, 9, 10, 14, 12, 13};
            DWORD t0 = GetTickCount();
            int same = 0;
            for (int i : order) {
                std::vector<uint8_t> d;
                if (NativeArchiveGet(so->items[i].archive, so->items[i].pos, d, &e2) && d == ref[i] && !d.empty()) same++;
            }
            DWORD ms = GetTickCount() - t0;
            CHECK(same == 15, "solid RAR, slightly out-of-order requests: %d/15 identical (%lu ms)", same, ms);
        }
    }

    printf("[15] folders where no .spz is written\n");
    {
        wchar_t win[MAX_PATH];
        GetSystemWindowsDirectoryW(win, MAX_PATH);
        std::wstring drv = std::wstring(win).substr(0, 2);
        printf("       Windows: %s\n", N(win).c_str());
        const wchar_t* blocked[] = {L"\\Windows", L"\\Windows\\System32", L"\\Temp", L"\\Program Files", L"\\Program Files\\App\\img",
                                    L"\\Program Files (x86)", L"\\ProgramData\\x", L"\\", L"\\.", L"\\amd", L"\\INTEL\\gfx",
                                    L"\\NVIDIA", L"\\Logs", L"\\PerfLogs", L"\\uninstall\\a", L"/windows/temp"};
        int nb = 0;
        for (const wchar_t* b : blocked) {
            bool allowed = ThumbCacheAllowedInDir(drv + b);
            if (!allowed) nb++;
            else printf("       not blocked: %s\n", N(drv + b).c_str());
        }
        CHECK(nb == (int)(sizeof blocked / sizeof blocked[0]), "system folders of the Windows drive blocked (%d/%zu)", nb,
              sizeof blocked / sizeof blocked[0]);
        CHECK(!ThumbCacheAllowedInDir(L"\\\\?\\" + drv + L"\\Windows\\x") && !ThumbCacheAllowedInDir(L"\\\\?\\" + drv + L"\\"),
              "long-path form (\\\\?\\C:\\...) blocked as well");
        CHECK(ThumbCacheAllowedInDir(drv + L"\\Program Files Extra") && ThumbCacheAllowedInDir(drv + L"\\Pictures") &&
                  ThumbCacheAllowedInDir(drv + L"\\Program Data") && ThumbCacheAllowedInDir(drv + L"\\Users\\x") &&
                  ThumbCacheAllowedInDir(L"Z:\\") && ThumbCacheAllowedInDir(L"Z:\\Windows") && ThumbCacheAllowedInDir(pics),
              "similar names, other drives and normal folders allowed");
        std::wstring hid = base + L"\\hidden_test", sub = hid + L"\\sub";
        CreateDirectoryW(hid.c_str(), nullptr);
        CreateDirectoryW(sub.c_str(), nullptr);
        SetFileAttributesW(hid.c_str(), FILE_ATTRIBUTE_HIDDEN);
        CHECK(!ThumbCacheAllowedInDir(hid) && !ThumbCacheAllowedInDir(sub), "hidden folder and folders inside it blocked");
        ThumbCacheFile tf;
        ThumbCacheEntry te;
        te.key = L"x.jpg";
        tf.entries.push_back(te);
        CHECK(!SaveThumbCache(sub + L"\\_thumbnail.spz", tf) && !FileExists(sub + L"\\_thumbnail.spz"), "SaveThumbCache refuses there");
        SetFileAttributesW(hid.c_str(), FILE_ATTRIBUTE_NORMAL);
        CHECK(ThumbCacheAllowedInDir(sub), "allowed again once the folder is not hidden");
        RemoveDirectoryW(sub.c_str());
        RemoveDirectoryW(hid.c_str());
        Collection ac;
        ac.isArchive = true;
        ac.source = drv + L"\\Program Files\\comic.zip";
        CHECK(!ThumbCacheAllowed(ac), "archive inside a blocked folder: its .spz is blocked too");
        CHECK(!ThumbCacheAllowedInDir(L"Z:\\$Recycle.Bin") && !ThumbCacheAllowedInDir(L"Z:\\$RECYCLE.BIN\\S-1-5-21-1\\$R123") &&
                  !ThumbCacheAllowedInDir(drv + L"\\$Recycle.Bin\\x") && !ThumbCacheAllowedInDir(L"D:\\RECYCLER\\a") &&
                  !ThumbCacheAllowedInDir(L"E:\\Recycled") && !ThumbCacheAllowedInDir(L"\\\\server\\share\\$Recycle.Bin\\y") &&
                  ThumbCacheAllowedInDir(L"Z:\\home\\$Recycle.Bin.old") && ThumbCacheAllowedInDir(L"Z:\\pics\\RECYCLER"),
              "Recycle Bin of every drive blocked (only at the drive root; similar names allowed)");
        ac.source = drv + L"\\comic.zip";
        CHECK(!ThumbCacheAllowed(ac), "archive at the root of the Windows drive: blocked");
    }

    printf("[16] ZIP / RAR: plug-in first when one is loaded, else the built-in reader\n");
    {
        std::wstring e2, pz = base + L"\\plugins_zip", arcs = base + L"\\arcs\\";
        g_spi.Start(pz, &e2);
        CHECK(g_spi.IsArchiveExt(L"zip") && g_spi.IsArchiveExt(L"rar"), "test plug-in claiming *.zip / *.rar loaded");
        auto fz = BuildArchiveCollection(pz + L"\\fake.zip", &e2);
        auto fr = BuildArchiveCollection(pz + L"\\fake.rar", &e2);
        CHECK(fz && !fz->items.empty() && !fz->items[0].nativeArc && fr && !fr->items.empty() && !fr->items[0].nativeArc,
              "plug-in format named .zip / .rar: read by the plug-in");
        if (fz) {
            int okc = 0;
            for (auto& it : fz->items) { ImagePtr im = LoadItemImage(it, 0, &e2); if (im) okc++; }
            CHECK(okc == (int)fz->items.size(), "  its images extracted through the plug-in (%d/%zu)", okc, fz->items.size());
        }
        auto rz = BuildArchiveCollection(arcs + L"book.zip", &e2);
        auto rr = BuildArchiveCollection(arcs + L"book5.rar", &e2);
        CHECK(rz && rz->items.size() == 5 && rz->items[0].nativeArc && rr && rr->items.size() == 5 && rr->items[0].nativeArc,
              "real ZIP / RAR the plug-in does not support: built-in reader used as the fallback");
        auto lz = BuildArchiveCollection(arcs + L"t_lh5_lv1.lzh", &e2);
        CHECK(lz && lz->items[0].nativeArc, "LZH without an LZH plug-in: built-in");
        g_spi.Start(plugins, &e2);  // no plug-in for ZIP / RAR
        fz = BuildArchiveCollection(pz + L"\\fake.zip", &e2);
        rz = BuildArchiveCollection(arcs + L"book.zip", &e2);
        CHECK(!fz && rz && rz->items[0].nativeArc, "without a ZIP plug-in: built-in reader (%s)", N(e2).c_str());
    }

    printf("[17] images / LZH: plug-in first when one claims the extension, else Windows (WIC) / built-in\n");
    {
        std::wstring e2, pi = base + L"\\plugins_img", arcs = base + L"\\arcs\\";
        g_spi.Start(pi, &e2);
        CHECK(g_spi.IsImageExt(L"png") && g_spi.IsImageExt(L"jpg") && g_spi.IsArchiveExt(L"lzh"), "test plug-ins claiming *.png / *.jpg / *.lzh loaded");
        Item fp;
        fp.kind = ItemKind::Image;
        fp.path = pi + L"\\fake.png";
        fp.name = L"fake.png";
        ImagePtr im = LoadItemImage(fp, 0, &e2);
        CHECK(im && im->w == 300, "plug-in format named .png: decoded by the plug-in (%dx%d)", im ? im->w : 0, im ? im->h : 0);
        ImagePtr th = LoadItemThumb(fp, 80, 0, &e2);
        CHECK(th && std::max(th->w, th->h) == 80, "  thumbnail through the plug-in %dx%d", th ? th->w : 0, th ? th->h : 0);
        im = LoadItemImage(find(L"photo_01.png"), 0, &e2);
        CHECK(im && im->w == 4000 && Near(Px(im, 10, 10), 0x000000, 2), "real PNG the plug-in does not support: Windows (WIC), transparency composited");
        auto lz = BuildArchiveCollection(pi + L"\\fake.lzh", &e2);
        CHECK(lz && !lz->items.empty() && !lz->items[0].nativeArc, "plug-in format named .lzh: read by the plug-in");
        lz = BuildArchiveCollection(arcs + L"t_lh5_lv1.lzh", &e2);
        CHECK(lz && lz->items.size() == 5 && lz->items[0].nativeArc, "real LZH the plug-in does not support: built-in reader");
        int okc = 0;
        if (lz) for (auto& it : lz->items) { ImagePtr x = LoadItemImage(it, 0, &e2); if (x) okc++; }
        CHECK(okc == 5, "  its jpg / png / bmp decoded (plug-in tried first for jpg / png, then WIC): %d/5", okc);
        g_spi.Start(plugins, &e2);
        im = LoadItemImage(fp, 0, &e2);
        CHECK(im && LoadItemImage(find(L"photo_01.png"), 0, &e2),
              "without a PNG plug-in: Windows (WIC) first, other image plug-ins only as the last resort (fake.png still read)");
    }

    {
        printf("[18] WebP (built-in decoder)\n");
        const std::wstring wd = base + L"\\..\\webp\\";
        std::wstring e2;
        auto item = [&](const wchar_t* n) {
            Item it;
            it.kind = ItemKind::Image;
            it.path = wd + n;
            it.name = n;
            return it;
        };
        CHECK(IsImageExt(L"webp"), "*.webp is an image extension");
        auto wc = BuildFolderCollection(base + L"\\..\\webp", &e2);
        int nw = 0;
        if (wc) for (auto& it : wc->items) if (it.kind == ItemKind::Image) nw++;
        CHECK(nw == 4, "folder catalog lists the 4 .webp files: %d", nw);
        ImagePtr im = LoadItemImage(item(L"lossy.webp"), 0, &e2);
        CHECK(im && im->w == 1200 && im->h == 800 && Near(Px(im, 600, 400), 0xFFDC00, 24), "lossy: 1200x800, centre yellow (%06X)",
              im ? Px(im, 600, 400) : 0);
        ImagePtr th = LoadItemThumb(item(L"lossy.webp"), 80, 0, &e2);
        CHECK(th && th->w == 80 && th->h == 53, "  thumbnail scaled while decoding: %dx%d", th ? th->w : 0, th ? th->h : 0);
        im = LoadItemImage(item(L"alpha_lossless.webp"), RGB(255, 255, 255), &e2);
        CHECK(im && Near(Px(im, 10, 10), 0xFF0000, 2) && Near(Px(im, 290, 10), 0xFFFFFF, 2),
              "lossless with alpha: opaque red, transparent part composited onto the background (%06X / %06X)",
              im ? Px(im, 10, 10) : 0, im ? Px(im, 290, 10) : 0);
        im = LoadItemImage(item(L"anim.webp"), 0, &e2);
        CHECK(im && im->w == 160 && Near(Px(im, 80, 60), 0x00C800, 4), "animated: the first frame (green) %dx%d %06X",
              im ? im->w : 0, im ? im->h : 0, im ? Px(im, 80, 60) : 0);
        e2.clear();
        im = LoadItemImage(item(L"broken.webp"), 0, &e2);
        CHECK(!im && !e2.empty(), "broken file: not decoded, message: %s", N(e2).c_str());
        auto zc = BuildArchiveCollection(wd + L"inzip.zip", &e2);
        int zok = 0;
        if (zc) for (auto& it : zc->items) { ImagePtr x = LoadItemImage(it, 0, &e2); if (x && (x->w == 1200 || x->w == 160)) zok++; }
        CHECK(zc && zok == 2, "WebP inside a ZIP: %d/2 decoded", zok);
    }

    {
        printf("[19] thumbnails: transparency on a checkerboard (theme independent); OtherFiles in archives\n");
        std::wstring e3;
        Item it;
        it.kind = ItemKind::Image;
        it.path = base + L"\\..\\webp\\alpha_lossless.webp";
        it.name = L"alpha_lossless.webp";
        ImagePtr th = LoadItemThumb(it, 80, kCheckerBg, &e3);  // 300x200 -> 80x53, right half transparent
        bool ok = th && th->w == 80;
        uint32_t a = ok ? Px(th, 41, 1) : 0, b = ok ? Px(th, 49, 1) : 0, c = ok ? Px(th, 41, 9) : 0;
        CHECK(ok && Near(Px(th, 5, 5), 0xFF0000, 4) && a != b && a != c && (a == 0xC8C8C8 || a == 0xA4A4A4) &&
                  (b == 0xC8C8C8 || b == 0xA4A4A4),
              "webp: opaque part kept, transparent part = gray squares of 8 px (%06X %06X %06X)", a, b, c);
        Item pi;
        pi.kind = ItemKind::Image;
        pi.path = pics + L"\\photo_01.png";
        pi.name = L"photo_01.png";
        ImagePtr pt = LoadItemThumb(pi, 80, kCheckerBg, &e3);
        uint32_t p0 = pt ? Px(pt, 0, 0) : 0;
        CHECK(pt && (p0 == 0xC8C8C8 || p0 == 0xA4A4A4 || Near(p0, 0xC8C8C8, 3) || Near(p0, 0xA4A4A4, 3)),
              "PNG through Windows (WIC): transparent corner on the checkerboard (%06X)", p0);
        auto zc = BuildArchiveCollection(base + L"\\..\\webp\\inzip.zip", &e3);
        size_t n0 = zc ? zc->items.size() : 0;
        g_settings.showOtherFiles = true;
        auto zo = BuildArchiveCollection(base + L"\\..\\webp\\mixed.zip", &e3);
        int other = 0, img = 0;
        if (zo) for (auto& x : zo->items) (x.kind == ItemKind::Other ? other : img)++;
        g_settings.showOtherFiles = false;
        auto zh = BuildArchiveCollection(base + L"\\..\\webp\\mixed.zip", &e3);
        printf("       archive with OtherFiles=Show: %d images, %d other; Hide: %zu items; zip %zu\n", img, other,
               zh ? zh->items.size() : 0, n0);
        CHECK(zo && zh && img == 1 && other == 1 && zh->items.size() == 1, "archive: readme.txt listed only with Show, folder entry never");
    }

    printf("[20] [Cache] NoWrite: no .spz is ever written\n");
    {
        const std::wstring ini = JoinPath(ExeDir(), L"spiviewer64.ini");
        const Settings saved = g_settings;
        DeleteFileW(ini.c_str());
        g_settings.Load();
        wchar_t v[64] = {};
        GetPrivateProfileStringW(L"Cache", L"NoWrite", L"?", v, 64, ini.c_str());
        CHECK(!g_settings.spzNoWrite && wcscmp(v, L"0") == 0, "new INI: [Cache] NoWrite=0 (writing allowed by default)");
        CHECK(!g_settings.restoreCatalogs, "new INI: [Catalog] RestoreCatalogs off (the last folder's catalog opens)");
        CHECK(!g_settings.showWindowList && g_settings.windowListTopmost && !g_settings.windowListPos,
              "new INI: window list off, always on top when shown, no position yet (right edge of the main display)");
        {  // the close button ("×") of image windows: [View] CloseButton on, [Display] CloseButtonSize 24 (16-128)
            wchar_t cv[16] = {};
            GetPrivateProfileStringW(L"Display", L"CloseButtonSize", L"?", cv, 16, ini.c_str());
            const bool def = g_settings.closeButton && g_settings.closeButtonSize == 24 && wcscmp(cv, L"24") == 0;
            int got[3] = {};
            const wchar_t* vals[3] = {L"5", L"999", L"48"};
            for (int i = 0; i < 3; i++) {
                WritePrivateProfileStringW(L"Display", L"CloseButtonSize", vals[i], ini.c_str());
                g_settings.Load();
                got[i] = g_settings.closeButtonSize;
            }
            WritePrivateProfileStringW(L"View", L"CloseButton", L"0", ini.c_str());
            g_settings.Load();
            const bool off = !g_settings.closeButton;
            WritePrivateProfileStringW(L"View", L"CloseButton", nullptr, ini.c_str());
            WritePrivateProfileStringW(L"Display", L"CloseButtonSize", L"", ini.c_str());
            g_settings.Load();
            CHECK(def && got[0] == 16 && got[1] == 128 && got[2] == 48 && off && g_settings.closeButton && g_settings.closeButtonSize == 24,
                  "close button: on and 24 by default (written to a new INI), size kept in 16-128, CloseButton=0 hides it");
        }
        {  // [View] ReverseKeys: off by default; saved by the menu and read back
            const bool def = !g_settings.reverseKeys;
            g_settings.reverseKeys = true;
            g_settings.Save();
            wchar_t av[16] = {};
            GetPrivateProfileStringW(L"View", L"ReverseKeys", L"?", av, 16, ini.c_str());
            g_settings.reverseKeys = false;
            g_settings.Load();
            const bool back = g_settings.reverseKeys && wcscmp(av, L"1") == 0;
            WritePrivateProfileStringW(L"View", L"ReverseKeys", L"0", ini.c_str());
            g_settings.Load();
            CHECK(def && back && !g_settings.reverseKeys, "[View] ReverseKeys: off by default, 1 / 0 saved and read back");
        }
        CHECK(g_settings.wheelMode == WHEEL_ZOOM_MAG, "new INI: wheel up = enlarge, down = reduce, wheel button held = 2x (%d)", g_settings.wheelMode);
        CHECK(g_settings.gifAnimation && !g_settings.gifSmoothZoomIn,
              "new INI: [View] GifAnimation on (animated GIF plays), GifSmoothZoomIn off (GIF enlarged dot by dot)");
        {  // [Display] BookmarkColor (the 12 icon colors, default Purple)
            wchar_t bcv[64] = {};
            GetPrivateProfileStringW(L"Display", L"BookmarkColor", L"?", bcv, 64, ini.c_str());
            bool def = wcscmp(bcv, L"Purple") == 0 && g_settings.bookmarkColor == ICON_COLOR_PURPLE;
            WritePrivateProfileStringW(L"Display", L"BookmarkColor", L"navy", ini.c_str());
            g_settings.Load();
            bool navy = g_settings.bookmarkColor == ICON_COLOR_NAVY;
            WritePrivateProfileStringW(L"Display", L"BookmarkColor", L"Rainbow", ini.c_str());
            g_settings.Load();
            bool unknown = g_settings.bookmarkColor == ICON_COLOR_PURPLE;
            CHECK(def && navy && unknown, "[Display] BookmarkColor: Purple by default, names in any case, unknown -> Purple");
        }
        WritePrivateProfileStringW(L"Cache", L"NoWrite", L"1", ini.c_str());
        g_settings.Load();
        const std::wstring dir = base + L"\\nowrite_test", spz = dir + L"\\_thumbnail.spz";
        CreateDirectoryW(dir.c_str(), nullptr);
        ThumbCacheFile tf;
        ThumbCacheEntry te;
        te.key = L"x.jpg";
        tf.entries.push_back(te);
        bool refused = g_settings.spzNoWrite && !SaveThumbCache(spz, tf) && !FileExists(spz) && !FileExists(spz + L".tmp");
        WritePrivateProfileStringW(L"Cache", L"NoWrite", L"0", ini.c_str());
        g_settings.Load();
        bool written = !g_settings.spzNoWrite && SaveThumbCache(spz, tf) && FileExists(spz);
        CHECK(refused && written, "NoWrite=1: SaveThumbCache writes nothing (no .spz, no .tmp); NoWrite=0: written");
        SetFileAttributesW(spz.c_str(), FILE_ATTRIBUTE_NORMAL);
        DeleteFileW(spz.c_str());
        RemoveDirectoryW(dir.c_str());
        DeleteFileW(ini.c_str());
        g_settings = saved;
    }

    printf("[21] bookmarks (しおり) in the .spz\n");
    {
        const std::wstring dir = base + L"\\marks_test", spz = dir + L"\\_thumbnail.spz";
        CreateDirectoryW(dir.c_str(), nullptr);
        CopyFileW((pics + L"\\photo_01.png").c_str(), (dir + L"\\a.png").c_str(), FALSE);
        CopyFileW((pics + L"\\photo_02.jpg").c_str(), (dir + L"\\b.jpg").c_str(), FALSE);
        DeleteFileW(spz.c_str());
        std::wstring e2;
        auto mc = BuildFolderCollection(dir, &e2);
        CHECK(mc && MarksReadable(*mc) && MarksWritable(*mc) && ThumbCachePath(*mc) == spz, "folder may have bookmarks");
        const uint32_t P = MarkFromColor(ICON_COLOR_PURPLE), N = MarkFromColor(ICON_COLOR_NAVY);
        {
            MarkSetPtr ms = AcquireMarks(spz);
            bool empty = ms && ms->marks.empty();
            ms->marks[L"a.png"] = P;
            bool saved = SaveMarksToFile(spz, *mc, *ms, 80, kCheckerBg);
            ThumbCacheFile f;
            bool ok = LoadThumbCache(spz, f) && f.entries.size() == 1 && f.entries[0].key == L"a.png" &&
                      MarkOfFlags(f.entries[0].flags) == P && !(f.entries[0].flags & THUMB_FAILED) && f.entries[0].data.empty();
            CHECK(empty && saved && ok && FileExists(spz),
                  "no .spz yet: one is made with a bookmark-only entry (no thumbnail)");
            CHECK(AcquireMarks(spz) == ms, "the same bookmarks are shared while in use");
            ms->marks.clear();
            bool removed = SaveMarksToFile(spz, *mc, *ms, 80, kCheckerBg) && !FileExists(spz);
            CHECK(removed, "last bookmark removed from a .spz that only kept bookmarks: the file is deleted");
        }
        // a .spz with thumbnails: bookmarks change only the flags, the thumbnails stay
        ThumbCacheFile t;
        t.thumb = 80;
        t.bg = kCheckerBg;
        for (const wchar_t* k : {L"a.png", L"b.jpg"}) {
            ThumbCacheEntry e;
            e.key = k;
            e.data = {1, 2, 3};
            for (auto& it : mc->items) if (it.name == k) { e.size = it.size; e.time = it.time; }
            t.entries.push_back(e);
        }
        t.entries[0].flags = P << kMarkShift;  // a.png bookmarked
        SaveThumbCache(spz, t);
        {
            MarkSetPtr ms = AcquireMarks(spz);  // read again (nobody held the old set)
            bool read = ms->Get(L"a.png") == P && ms->Get(L"b.jpg") == 0;
            ms->marks.erase(L"a.png");
            ms->marks[L"b.jpg"] = N;
            SaveMarksToFile(spz, *mc, *ms, 80, kCheckerBg);
            ThumbCacheFile f;
            LoadThumbCache(spz, f);
            bool ok = f.entries.size() == 2 && f.entries[0].data.size() == 3 && f.entries[1].data.size() == 3 &&
                      MarkOfFlags(f.entries[0].flags) == 0 && MarkOfFlags(f.entries[1].flags) == N;
            CHECK(read && ok, "bookmarks read from the flags; changed without losing the thumbnails");
            ms->marks.clear();
            ms->marks[L"gone.jpg"] = P;  // a file that is not there any more: not written
            SaveMarksToFile(spz, *mc, *ms, 80, kCheckerBg);
            LoadThumbCache(spz, f);
            CHECK(f.entries.size() == 2 && MarkOfFlags(f.entries[0].flags) == 0 && MarkOfFlags(f.entries[1].flags) == 0,
                  "all removed: flags cleared, thumbnails kept, bookmarks of missing files dropped");
        }
        {  // archives (and <archive>.spz) can have bookmarks too
            CopyFileW((base + L"\\arcs\\book.zip").c_str(), (dir + L"\\c.zip").c_str(), FALSE);
            auto ac = BuildFolderCollection(dir, &e2);
            MarkSetPtr ms = AcquireMarks(spz);
            ms->marks[L"c.zip"] = P;
            SaveMarksToFile(spz, *ac, *ms, 80, kCheckerBg);
            ThumbCacheFile f;
            LoadThumbCache(spz, f);
            bool found = false;
            for (auto& e : f.entries) found = found || (e.key == L"c.zip" && MarkOfFlags(e.flags) == P && e.data.empty());
            CHECK(ac && found, "archive bookmarked: an entry of its own in the folder's .spz");
            ms->marks.clear();
            SaveMarksToFile(spz, *ac, *ms, 80, kCheckerBg);
            DeleteFileW((dir + L"\\c.zip").c_str());
        }
        {  // colors of the bookmarks: 2..13 = the 12 icon colors; other values (1, 14, 15) are no bookmark
            bool all = true;
            for (int c = 0; c < ICON_COLOR_COUNT; c++)
                all = all && ColorOfMark(MarkFromColor(c)) == c && MarkOfFlags(MarkFromColor(c) << kMarkShift) == MarkFromColor(c);
            bool none = MarkOfFlags(1u << kMarkShift) == 0 && MarkOfFlags(14u << kMarkShift) == 0 && MarkOfFlags(15u << kMarkShift) == 0;
            CHECK(all && none && MarkFromColor(ICON_COLOR_PINK) == 11, "bookmark colors: each of the 12 colors kept as its own value; 1 / 14 / 15 read as none");
        }
        g_settings.spzNoWrite = true;
        CHECK(MarksReadable(*mc) && !MarksWritable(*mc), "[Cache] NoWrite=1: bookmarks shown but not changed");
        g_settings.spzNoWrite = false;
        SetFileAttributesW(spz.c_str(), FILE_ATTRIBUTE_NORMAL);
        DeleteFileW(spz.c_str());
        DeleteFileW((dir + L"\\a.png").c_str());
        DeleteFileW((dir + L"\\b.jpg").c_str());
        RemoveDirectoryW(dir.c_str());
    }

    printf("[22] animated GIF (frames composed one at a time)\n");
    {
        const std::wstring gd = base + L"\\gif";
        auto gc = BuildFolderCollection(gd, &err);
        auto gfind = [&](const wchar_t* n) -> Item { if (gc) for (auto& it : gc->items) if (it.name == n) return it; return Item(); };
        const COLORREF bg = RGB(0, 0, 0);
        auto px = [](const Image& im, int x, int y) { return im.px[(size_t)y * im.w + x] & 0xFFFFFF; };  // 0xRRGGBB
        auto open = [&](const Item& it) {
            std::unique_ptr<ImageAnim> a = ImageAnim::Read(it);
            if (a && !a->Open()) a.reset();
            return a;
        };
        {
            auto a = open(gfind(L"anim_loop.gif"));
            ImagePtr out = a ? Image::Create(a->Width(), a->Height()) : nullptr;
            bool ok = a && out && a->Frames() == 4 && a->Plays() == 0 && a->Width() == 120 && a->Height() == 80;
            const uint32_t want[4] = {0xFF0000, 0x00C800, 0x0000FF, 0xFFC800};
            for (int i = 0; ok && i < 4; i++) ok = a->Render(i, *out, bg) && px(*out, 60, 60) == want[i] && a->DelayMs() == 200;
            bool order = ok && !a->Render(2, *out, bg) && a->Render(0, *out, bg) && px(*out, 60, 60) == want[0];  // in order, or back to 0
            CHECK(ok && order, "anim_loop.gif: 4 frames, loops forever, 200 ms each, colors of each frame; frames only in order");
        }
        {
            auto once = open(gfind(L"anim_once.gif"));
            auto twice = open(gfind(L"anim_twice.gif"));
            CHECK(once && twice && once->Plays() == 1 && twice->Plays() == 2,
                  "no loop block: played once; NETSCAPE2.0 loop 1: played twice (%d / %d)", once ? once->Plays() : -1,
                  twice ? twice->Plays() : -1);
        }
        {  // disposal 2 on a transparent background: only the square of the current frame is there
            auto a = open(gfind(L"anim_dispose2.gif"));
            ImagePtr out = a ? Image::Create(a->Width(), a->Height()) : nullptr;
            bool ok = a && out && a->Frames() == 6;
            for (int i = 0; ok && i <= 3; i++) ok = a->Render(i, *out, bg);
            ok = ok && px(*out, 3 * 15 + 7, 27) == 0xFF00FF && px(*out, 2 * 15 + 7, 27) == 0 && px(*out, 7, 27) == 0 && px(*out, 95, 5) == 0;
            CHECK(ok, "anim_dispose2.gif: transparent background, disposal 2 clears the previous square");
        }
        {  // disposal 3: each overlay is taken back before the next one
            auto a = open(gfind(L"anim_dispose3.gif"));
            ImagePtr out = a ? Image::Create(a->Width(), a->Height()) : nullptr;
            bool ok = a && out && a->Frames() == 5;
            for (int i = 0; ok && i <= 3; i++) ok = a->Render(i, *out, bg);
            // frame 3: ellipse at x 36..54 only (the one of frame 2 at 24..42 is gone where frame 3 does not cover it)
            ok = ok && px(*out, 45, 39) == 0xFAFA00 && px(*out, 27, 39) == 0x2828A0 && px(*out, 15, 39) == 0x2828A0;
            CHECK(ok, "anim_dispose3.gif: disposal 3 restores the canvas before each overlay");
        }
        {
            auto st = open(gfind(L"still.gif"));
            const uint64_t before = ImageMemoryUsed();
            auto a = ImageAnim::Read(gfind(L"anim_loop.gif"));
            const uint64_t held = ImageMemoryUsed() - before;
            a.reset();
            CHECK(!st && held > 0 && ImageMemoryUsed() == before,
                  "a still GIF is not animated; the GIF bytes are counted as image memory (%llu bytes) and released",
                  (unsigned long long)held);
        }
        {  // in a ZIP
            std::wstring e;
            auto z = BuildArchiveCollection(gd + L"\\anims.zip", &e);
            Item it;
            if (z) for (auto& x : z->items) if (x.name == L"anim_loop.gif") it = x;
            auto a = open(it);
            CHECK(z && a && a->Frames() == 4, "animated GIF inside a ZIP");
        }
        {  // not a GIF
            auto a = ImageAnim::Read(find(L"photo_01.png"));
            CHECK(!a, "a PNG is not read as a GIF");
        }
        {  // over [Memory] LimitMB: the GIF's bytes are not read (and nothing stays counted)
            const uint32_t lim = g_settings.memLimitMB;
            g_settings.memLimitMB = 1;  // 1 MB
            ImagePtr fill = Image::Create(500, 500);  // ~1 MB: the limit is reached
            const uint64_t before = ImageMemoryUsed();
            auto a = ImageAnim::Read(gfind(L"anim_loop.gif"));
            const bool refused = !a && ImageMemoryUsed() == before;
            fill.reset();
            g_settings.memLimitMB = lim;
            CHECK(refused, "animated GIF over the memory limit: not read, image memory unchanged");
        }
    }

    printf("[23] cursors (.cur) and animated cursors (.ani)\n");
    {
        const std::wstring cd = base + L"\\cursor";
        std::wstring e;
        auto cc = BuildFolderCollection(cd, &e);
        auto cfind = [&](const wchar_t* n) -> Item { if (cc) for (auto& it : cc->items) if (it.name == n) return it; return Item(); };
        int images = 0;
        if (cc) for (auto& it : cc->items) if (it.kind == ItemKind::Image) images++;
        CHECK(cc && cfind(L"spin.ani").kind == ItemKind::Image && cfind(L"arrow_bmp.cur").kind == ItemKind::Image && images == 9,
              "catalog: .ani and .cur are images (%d)", images);
        const COLORREF bg = RGB(0, 0, 0);
        auto px = [](const Image& im, int x, int y) { return im.px[(size_t)y * im.w + x] & 0xFFFFFF; };
        {
            ImagePtr a = LoadItemImage(cfind(L"arrow_bmp.cur"), bg, &e), b = LoadItemImage(cfind(L"arrow_png.cur"), bg, &e);
            ImagePtr m = LoadItemImage(cfind(L"multi.cur"), bg, &e);
            CHECK(a && a->w == 32 && px(*a, 16, 16) == 0xFF0000 && px(*a, 0, 0) == 0 && b && b->w == 48 && px(*b, 24, 24) == 0x0080FF &&
                      m && m->w == 48 && px(*m, 24, 24) == 0x00C800,
                  "cursors: 32 px BMP (red, transparent corner), 48 px PNG (blue), 3 sizes -> the largest (48 px, green)");
            ImagePtr ic = LoadItemImage(cfind(L"multi.ico"), bg, &e);
            CHECK(cfind(L"multi.ico").kind == ItemKind::Image && ic && ic->w == 48 && px(*ic, 24, 24) == 0x00C800,
                  ".ico with 3 sizes: listed, the largest (48 px, green) is shown");
            ImagePtr mo = LoadItemImage(cfind(L"mono.cur"), RGB(0, 0, 255), &e);
            CHECK(mo && mo->w == 32 && px(*mo, 4, 10) == 0xFFFFFF && px(*mo, 28, 10) == 0x0000FF,
                  "1-bit cursor with an AND mask: white left half, right half transparent (background)");
            ImagePtr t = LoadItemThumb(cfind(L"spin.ani"), 16, bg, &e);
            ImagePtr s1 = LoadItemImage(cfind(L"spin.ani"), bg, &e), q = LoadItemImage(cfind(L"seq.ani"), bg, &e);
            CHECK(t && t->w == 16 && s1 && s1->w == 32 && px(*s1, 16, 16) == 0xFF0000 && q && px(*q, 16, 16) == 0x0000FF,
                  "still .ani: the first step (spin: red; seq: frame 2 = blue), thumbnail scaled down");
            ImagePtr br = LoadItemImage(cfind(L"broken.ani"), bg, &e);
            CHECK(!br, "a broken .ani cannot be read (%s)", N(e).c_str());
        }
        auto open = [&](const Item& it) {
            std::unique_ptr<ImageAnim> a = ImageAnim::Read(it);
            if (a && !a->Open()) a.reset();
            return a;
        };
        {
            auto a = open(cfind(L"spin.ani"));
            ImagePtr out = a ? Image::Create(a->Width(), a->Height()) : nullptr;
            bool ok = a && out && a->Frames() == 4 && a->Plays() == 0 && a->Width() == 32;
            const uint32_t want[4] = {0xFF0000, 0x00C800, 0x0000FF, 0xFFC800};
            for (int i = 0; ok && i < 4; i++) ok = a->Render(i, *out, bg) && px(*out, 16, 16) == want[i] && a->DelayMs() == 200;
            CHECK(ok, "spin.ani: 4 frames, forever, 12/60 s = 200 ms each, colors of each frame");
        }
        {
            auto a = open(cfind(L"seq.ani"));
            ImagePtr out = a ? Image::Create(a->Width(), a->Height()) : nullptr;
            bool ok = a && out && a->Frames() == 4;
            const uint32_t want[4] = {0x0000FF, 0xFF0000, 0x00C800, 0xFF0000};
            const int ms[4] = {100, 200, 500, 200};
            for (int i = 0; ok && i < 4; i++) ok = a->Render(i, *out, bg) && px(*out, 16, 16) == want[i] && a->DelayMs() == ms[i];
            CHECK(ok, "seq.ani: steps follow \"seq \" (2, 0, 1, 0) with the times of \"rate\" (100 / 200 / 500 / 200 ms)");
        }
        {
            auto a = open(cfind(L"png.ani"));
            ImagePtr out = a ? Image::Create(a->Width(), a->Height()) : nullptr;
            CHECK(a && out && a->Frames() == 2 && a->Width() == 48 && a->Render(1, *out, bg) && px(*out, 24, 24) == 0x00C800 &&
                      a->DelayMs() == 250,
                  "png.ani: frames stored as PNG icons, 48 px, 250 ms");
            CHECK(!open(cfind(L"arrow_bmp.cur")) && !open(cfind(L"broken.ani")), "a .cur and a broken .ani are not animated");
        }
        {
            auto z = BuildArchiveCollection(cd + L"\\cursors.zip", &e);
            Item it;
            if (z) for (auto& x : z->items) if (x.name == L"spin.ani") it = x;
            ImagePtr st = z ? LoadItemImage(it, bg, &e) : nullptr;
            auto a = open(it);
            CHECK(z && it.kind == ItemKind::Image && st && st->w == 32 && a && a->Frames() == 4, ".ani inside a ZIP: listed, shown, animated");
        }
    }

    printf("[24] localization file ([Language] Dir and File, built-in Japanese)\n");
    {
        const std::wstring exe = ExeDir();
        const std::wstring ini = JoinPath(exe, L"spiviewer64.ini"), langDir = JoinPath(exe, L"lang"),
                           ja = JoinPath(langDir, L"ja_jp.txt"), en = JoinPath(langDir, L"en_test.txt"),
                           enHere = JoinPath(exe, L"en_test.txt");
        CreateDirectoryW(langDir.c_str(), nullptr);
        auto writeBytes = [](const std::wstring& path, const std::string& bytes) {
            HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
            DWORD put = 0;
            WriteFile(f, bytes.data(), (DWORD)bytes.size(), &put, nullptr);
            CloseHandle(f);
        };
        auto iniText = [&]() {
            HANDLE f = CreateFileW(ini.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            std::string b(1 << 20, '\0');
            DWORD got = 0;
            ReadFile(f, &b[0], (DWORD)b.size(), &got, nullptr);
            CloseHandle(f);
            return got > 2 ? std::wstring((const wchar_t*)(b.data() + 2), (got - 2) / 2) : std::wstring();
        };
        const Settings saved = g_settings;
        DeleteFileW(ja.c_str());
        DeleteFileW(ini.c_str());
        g_settings.Load();  // new INI, no lang\ja_jp.txt: the built-in Japanese
        std::wstring t = iniText();
        CHECK(LangFile().empty() && T("menu.open") == L"開く(&O)...\tCtrl+O" && T("cat.no_files") == L"表示できるファイルがありません",
              "no ja_jp.txt: the built-in Japanese is used");
        CHECK(t.find(L"[Language]\r\n; ") != std::wstring::npos && t.find(L"\r\nDir=lang\r\n") != std::wstring::npos &&
                  t.find(L"\r\nFile=ja_jp.txt\r\n") != std::wstring::npos && t.find(L"Dir=lang") < t.find(L"File=ja_jp.txt") &&
                  t.find(L"; テーマ（0: Windows の設定に合わせる") != std::wstring::npos &&
                  t.find(L"; Susie プラグイン (*.spi) のあるフォルダ") != std::wstring::npos,
              "new INI: [Language] Dir=lang, File=ja_jp.txt, explanations from the language data as ; comments");
        CHECK(TF("err.mem_limit", {L"2048"}).find(L"使用メモリの上限（2048 MB）") == 0 &&
                  TF("err.file_not_found", {L"a.jpg"}) == L"ファイルが見つかりません:\r\na.jpg",
              "{1} placeholders and \\n (CRLF)");
        CHECK(T("no.such.key") == L"[no.such.key]" && TF("no.such.key", {L"x"}) == L"[no.such.key]", "a key nobody has: shown as [key]");

        // a translation (UTF-8 with BOM) that has some keys only
        writeBytes(en, "\xEF\xBB\xBF; comment\r\n# another comment\r\n"
                       "menu.open=Open(&O)...\\tCtrl+O\r\n"
                       "  err.file_not_found = Not found:\\n{1}\r\n"
                       "status.mark=  Bookmark \r\n"
                       "about.lang=Language file: {1}\r\n"
                       "img.rotation=Rotated {1}\xC2\xB0 \\\\ {2}\n"
                       "broken line without equals\r\n");
        writeBytes(ini, "[Language]\r\nFile=en_test.txt\r\n");
        g_settings.Load();
        CHECK(LangFile() == en && T("menu.open") == L"Open(&O)...\tCtrl+O" && T("status.mark") == L"  Bookmark ",
              "[Language] File=en_test.txt (relative to Dir, lang by default): its texts, spaces kept");
        CHECK(TF("err.file_not_found", {L"b.png"}) == L" Not found:\r\nb.png" && TF("img.rotation", {L"90"}) == L"Rotated 90° \\ ",
              "key trimmed, value as written; \\\\ and a missing {2}");
        CHECK(T("cat.no_files") == L"表示できるファイルがありません" && T("menu.exit") == L"すべて閉じて終了(&X)",
              "keys the translation does not have: the built-in Japanese");
        t = iniText();
        CHECK(t.find(L"[Display]") == std::wstring::npos, "an existing INI is not extended");

        // a file that is not there, an emptied value, an absolute path
        writeBytes(ini, "[Language]\r\nFile=xx_none.txt\r\n");
        g_settings.Load();
        CHECK(LangFile().empty() && T("menu.open") == L"開く(&O)...\tCtrl+O", "missing file: the built-in Japanese");
        writeBytes(ini, "[Language]\r\nFile=\r\n");
        g_settings.Load();
        CHECK(iniText().find(L"File=\r\n") != std::wstring::npos && g_settings.langFileIni == L"ja_jp.txt" && LangFile().empty(),
              "emptied File= means ja_jp.txt (not written back)");
        writeBytes(ini, "[Language]\r\nFile=\"" + std::string(WToU8(en).c_str()) + "\"\r\n");
        g_settings.Load();
        CHECK(LangFile() == en && T("menu.open") == L"Open(&O)...\tCtrl+O", "absolute path in quotes");

        // [Language] Dir: "." = the exe folder, a relative path with "..", an absolute path in quotes, a missing folder
        CopyFileW(en.c_str(), enHere.c_str(), FALSE);
        writeBytes(ini, "[Language]\r\nDir=.\r\nFile=en_test.txt\r\n");
        g_settings.Load();
        CHECK(LangFile() == enHere && T("menu.open") == L"Open(&O)...\tCtrl+O", "Dir=. : the exe folder (path without .\\)");
        writeBytes(ini, "[Language]\r\nDir=lang\\..\\lang\r\nFile=en_test.txt\r\n");
        g_settings.Load();
        CHECK(LangFile() == en, "Dir=lang\\..\\lang: the path is normalized");
        writeBytes(ini, "[Language]\r\nDir=\"" + std::string(WToU8(langDir).c_str()) + "\"\r\nFile=\r\n");
        DeleteFileW(ja.c_str());
        g_settings.Load();
        CHECK(LangFile().empty() && g_settings.langFileIni == L"ja_jp.txt" && T("menu.open") == L"開く(&O)...\tCtrl+O",
              "absolute Dir in quotes, empty File: lang\\ja_jp.txt (not there: built-in Japanese)");
        writeBytes(ini, "[Language]\r\nDir=no_such_dir\r\nFile=en_test.txt\r\n");
        g_settings.Load();
        CHECK(LangFile().empty() && T("menu.open") == L"開く(&O)...\tCtrl+O", "Dir that is not there: built-in Japanese");
        writeBytes(ini, "[Language]\r\nDir=\r\nFile=en_test.txt\r\n");
        g_settings.Load();
        CHECK(LangFile() == en && g_settings.langDirIni == L"lang" && iniText().find(L"Dir=\r\n") != std::wstring::npos,
              "emptied Dir= means lang (not written back)");
        DeleteFileW(enHere.c_str());
        // lang\ja_jp.txt is used for a new INI's explanations too
        writeBytes(ja, "\xEF\xBB\xBFini.theme=Theme (0: Windows setting, 1: light, 2: dark; default 2)\r\nmenu.open=JA-FILE\r\n");
        DeleteFileW(ini.c_str());
        g_settings.Load();
        t = iniText();
        CHECK(LangFile() == ja && T("menu.open") == L"JA-FILE" &&
                  t.find(L"; Theme (0: Windows setting, 1: light, 2: dark; default 2)\r\nTheme=2") != std::wstring::npos &&
                  t.find(L"; フォルダの色: ") != std::wstring::npos,
              "new INI with ja_jp.txt: its explanations, the built-in ones for the rest");
        // the US English file of the distribution (lang/en_us.txt): complete, values in another order
        const std::wstring us = JoinPath(exe, L"..\\lang\\en_us.txt");
        CHECK(LangInit(us) && T("menu.open") == L"&Open...\tCtrl+O" && T("font.default") == L"Segoe UI" &&
                  TF("windows.count", {L"3", TN("windows.catalogs", 1), TN("windows.images", 2)}) == L"Open windows: 3 (1 catalog, 2 images)",
              "en_us.txt: English texts, font.default, {n} in another order");
        // plural forms and digit grouping of every shipped language
        {
            auto lang = [&](const wchar_t* f) { return LangInit(JoinPath(exe, std::wstring(L"..\\lang\\") + f)); };
            CHECK(lang(L"ja_jp.txt") && TN("status.files", 1) == L"1 ファイル" && TN("status.files", 12345) == L"12,345 ファイル" &&
                      TF("status.counts", {TN("status.files", 4), TN("status.folders", 1)}) == L"4 ファイル    1 フォルダ" &&
                      TF("windows.count", {L"3", TN("windows.catalogs", 1), TN("windows.images", 2)}) ==
                          L"開いているウインドウ: 3（カタログ 1 ／ 画像 2）" &&
                      TN("unit.bytes", 1234) == L"1,234 bytes" && TF("img.zoom", {L"31"}) == L"31%",
                  "ja: no plural forms");
            CHECK(lang(L"en_us.txt") && TN("status.files", 0) == L"0 files" && TN("status.files", 1) == L"1 file" &&
                      TN("status.folders", 2) == L"2 folders" && TN("unit.bytes", 1) == L"1 byte" && TN("unit.bytes", 1234) == L"1,234 bytes",
                  "en: one / other, 1,234");
            CHECK(lang(L"de_de.txt") && TN("status.files", 1) == L"1 Datei" && TN("status.files", 1234) == L"1.234 Dateien" &&
                      TN("windows.images", 1) == L"1 Bild" && FormatNumber(1234567) == L"1.234.567",
                  "de: one / other, 1.234");
            CHECK(lang(L"es_es.txt") && TN("status.files", 1) == L"1 archivo" && TN("status.files", 1234) == L"1234 archivos" &&
                      TN("status.files", 12345) == L"12.345 archivos" && TN("status.files", 2000000) == L"2.000.000 de archivos",
                  "es: one / many (millions) / other, grouping from 5 digits");
            CHECK(lang(L"fr_fr.txt") && TN("status.files", 0) == L"0 fichier" && TN("status.files", 1) == L"1 fichier" &&
                      TN("status.files", 2) == L"2 fichiers" && TN("status.files", 1000000) == L"1\u202F000\u202F000 de fichiers" &&
                      TN("unit.bytes", 1234) == L"1\u202F234 octets",
                  "fr: 0 and 1 singular, many, narrow no-break space");
            CHECK(lang(L"pl_pl.txt") && TN("status.files", 1) == L"1 plik" && TN("status.files", 2) == L"2 pliki" &&
                      TN("status.files", 4) == L"4 pliki" && TN("status.files", 5) == L"5 plików" && TN("status.files", 12) == L"12 plików" &&
                      TN("status.files", 14) == L"14 plików" && TN("status.files", 22) == L"22 pliki" && TN("status.files", 25) == L"25 plików" &&
                      TN("status.files", 112) == L"112 plików" && TN("status.files", 0) == L"0 plików" &&
                      TN("status.files", 1234) == L"1234 pliki" && TN("status.files", 12345) == L"12\u00A0345 plików",
                  "pl: one / few / many (2-4, 22-24 few; 12-14 many), grouping from 5 digits");
            CHECK(lang(L"cs_cz.txt") && TN("status.files", 1) == L"1 soubor" && TN("status.files", 2) == L"2 soubory" &&
                      TN("status.files", 4) == L"4 soubory" && TN("status.files", 5) == L"5 souborů" && TN("status.files", 0) == L"0 souborů" &&
                      TN("status.files", 22) == L"22 souborů",
                  "cs: one / few (2-4 only) / other");
            CHECK(lang(L"is_is.txt") && TN("status.files", 1) == L"1 skrá" && TN("status.files", 21) == L"21 skrá" &&
                      TN("status.files", 11) == L"11 skrár" && TN("status.files", 2) == L"2 skrár",
                  "is: 1, 21, 31 ... singular (not 11)");
            CHECK(lang(L"ga_ie.txt") && TN("status.files", 1) == L"1 chomhad" && TN("status.files", 2) == L"2 chomhad" &&
                      TN("status.files", 3) == L"3 chomhad" && TN("status.files", 7) == L"7 gcomhad" && TN("status.files", 11) == L"11 comhad" &&
                      TN("windows.images", 8) == L"8 n-íomhá",
                  "ga: one / two / few (3-6) / many (7-10, eclipsis) / other");
            CHECK(lang(L"cy_gb.txt") && TN("windows.images", 0) == L"0 delwedd" && TN("windows.images", 1) == L"1 ddelwedd" &&
                      TN("windows.images", 2) == L"2 ddelwedd" && TN("windows.images", 3) == L"3 delwedd" &&
                      TN("windows.images", 6) == L"6 delwedd" && TN("windows.images", 4) == L"4 delwedd",
                  "cy: zero / one / two / few / many / other");
            CHECK(lang(L"it_it.txt") && TN("windows.images", 1) == L"1 immagine" && TN("windows.images", 2) == L"2 immagini" &&
                      TN("windows.images", 3000000) == L"3.000.000 di immagini" && lang(L"pt_pt.txt") &&
                      TN("status.files", 1) == L"1 ficheiro" && TN("status.files", 0) == L"0 ficheiros" &&
                      TN("status.files", 1000000) == L"1\u00A0000\u00A0000 de ficheiros",
                  "it / pt_pt: one / many (millions) / other");
            // file times: fmt.date, fmt.time (12 / 24 hours, AM / PM) and fmt.datetime of each language
            {
                auto at = [](WORD y, WORD mo, WORD d, WORD h, WORD mi, WORD sec) {
                    SYSTEMTIME st = {};
                    st.wYear = y; st.wMonth = mo; st.wDay = d; st.wHour = h; st.wMinute = mi; st.wSecond = sec;
                    FILETIME l, u;
                    SystemTimeToFileTime(&st, &l);
                    LocalFileTimeToFileTime(&l, &u);
                    return ((uint64_t)u.dwHighDateTime << 32) | u.dwLowDateTime;
                };
                const uint64_t eve = at(2026, 3, 7, 21, 5, 9), noon = at(2026, 3, 7, 12, 0, 0), night = at(2026, 3, 7, 0, 30, 0);
                CHECK(lang(L"ja_jp.txt") && FormatFileTime(eve) == L"2026/03/07 21:05:09" && FormatFileTime(0) == L"不明",
                      "ja: 2026/03/07 21:05:09, 0 is unknown");
                CHECK(lang(L"en_us.txt") && FormatFileTime(eve) == L"3/7/2026 9:05:09 PM" && FormatFileTime(noon) == L"3/7/2026 12:00:00 PM" &&
                          FormatFileTime(night) == L"3/7/2026 12:30:00 AM",
                      "en_us: M/D/YYYY h:mm:ss AM/PM (12 noon PM, 0:30 is 12:30 AM)");
                CHECK(lang(L"en_gb.txt") && FormatFileTime(eve) == L"07/03/2026 21:05:09" && lang(L"de_de.txt") &&
                          FormatFileTime(eve) == L"07.03.2026 21:05:09" && lang(L"fi_fi.txt") && FormatFileTime(eve) == L"7.3.2026 21.05.09" &&
                          lang(L"hu_hu.txt") && FormatFileTime(night) == L"2026. 03. 07. 0:30:00" && lang(L"sv_se.txt") &&
                          FormatFileTime(eve) == L"2026-03-07 21:05:09",
                      "en_gb, de, fi, hu, sv: day/month order, dots, no leading zero hour");
                CHECK(lang(L"ko_kr.txt") && FormatFileTime(eve) == L"2026. 3. 7. 오후 9:05:09" && lang(L"zh_tw.txt") &&
                          FormatFileTime(night) == L"2026/3/7 上午 12:30:00" && lang(L"yue_hk.txt") &&
                          FormatFileTime(eve) == L"7/3/2026 下午9:05:09" && lang(L"el_gr.txt") && FormatFileTime(eve) == L"7/3/2026 9:05:09 μ.μ.",
                      "ko, zh_tw, yue, el: AM/PM before or after the 12-hour time");
            }
            CHECK(lang(L"ko_kr.txt") && TN("status.files", 1) == L"파일 1개" && TN("status.files", 3) == L"파일 3개" &&
                      lang(L"zh_cn.txt") && TN("status.files", 1) == L"1 个文件" && TN("status.files", 3) == L"3 个文件",
                  "ko / zh: no plural forms");
            // a translation with only some forms: KEY.other, then KEY, then the built-in Japanese
            writeBytes(en, "\xEF\xBB\xBFplural.rule=pl\r\nstatus.files.other=X {1}\r\n");
            CHECK(LangInit(en) && TN("status.files", 2) == L"X 2" && TN("status.folders", 2) == L"2 フォルダ" &&
                      FormatNumber(1234) == L"1,234",
                  "missing forms fall back (KEY.other, KEY, built-in); built-in digit grouping");
        }
        DeleteFileW(ja.c_str());
        DeleteFileW(en.c_str());
        DeleteFileW(ini.c_str());
        RemoveDirectoryW(langDir.c_str());
        LangInit(L"");
        g_settings = saved;
    }

    printf("[25] hostile files and messages (sizes, headers, links, posted pointers)\n");
    {
        const std::wstring dir = JoinPath(ExeDir(), L"sec_test");
        CreateDirectoryW(dir.c_str(), nullptr);
        auto put = [](const std::wstring& path, const std::string& bytes) {
            HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
            DWORD n = 0;
            WriteFile(f, bytes.data(), (DWORD)bytes.size(), &n, nullptr);
            CloseHandle(f);
        };
        auto fileItem = [](const std::wstring& path) {
            Item it;
            it.path = path;
            it.name = FileNameOf(path);
            return it;
        };
        auto crc32 = [](const std::string& d) {
            uint32_t c = 0xFFFFFFFFu;
            for (unsigned char ch : d) {
                c ^= ch;
                for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
            }
            return ~c;
        };
        auto be32 = [](uint32_t v) { std::string r(4, '\0'); for (int i = 0; i < 4; i++) r[i] = (char)(v >> (24 - 8 * i)); return r; };
        auto le = [](uint64_t v, int n) { std::string r((size_t)n, '\0'); for (int i = 0; i < n; i++) r[i] = (char)(v >> (8 * i)); return r; };
        auto chunk = [&](const char* type, const std::string& data) {
            std::string td = std::string(type, 4) + data;
            return be32((uint32_t)data.size()) + td + be32(crc32(td));
        };
        // PNG headers of a very wide image (only the header is real): a width of 2^30 makes the row stride
        // overflow to 0, and a decoder that divides by it would crash the viewer while making a thumbnail
        auto widePng = [&](uint32_t w, uint32_t h) {
            std::string ihdr = be32(w) + be32(h) + std::string("\x08\x02\x00\x00\x00", 5);
            return std::string("\x89PNG\r\n\x1a\n", 8) + chunk("IHDR", ihdr) +
                   chunk("IDAT", std::string("\x78\x9c\x03\x00\x00\x00\x00\x01", 8)) + chunk("IEND", "");
        };
        bool allRefused = true;
        for (uint32_t w : {1u << 30, (1u << 20) + 1, 0x7FFFFFFFu}) {
            const std::wstring f = JoinPath(dir, L"wide_" + std::to_wstring(w) + L".png");
            put(f, widePng(w, 1));
            std::wstring e;
            ImagePtr a1 = LoadItemImage(fileItem(f), 0, &e), a2 = LoadItemThumb(fileItem(f), 96, 0, &e);
            if (a1 || a2) allRefused = false;
        }
        // the same as a BMP of 118 bytes (Windows' BMP decoder accepts the header: refused by the size limit)
        for (int32_t w : {1 << 30, (1 << 20) + 1}) {
            std::string bih = le(40, 4) + le((uint32_t)w, 4) + le(1, 4) + le(1, 2) + le(32, 2) + le(0, 4) + le(0, 4) + le(2835, 4) +
                              le(2835, 4) + le(0, 4) + le(0, 4);
            std::string bmp = "BM" + le(14 + 40 + 64, 4) + le(0, 4) + le(54, 4) + bih + std::string(64, '\0');
            const std::wstring f = JoinPath(dir, L"wide_" + std::to_wstring(w) + L".bmp");
            put(f, bmp);
            std::wstring e2;
            ImagePtr a1 = LoadItemImage(fileItem(f), 0, &e2), a2 = LoadItemThumb(fileItem(f), 96, 0, &e2);
            if (a1 || a2) allRefused = false;
            DeleteFileW(f.c_str());
        }
        CHECK(allRefused, "PNG / BMP 2^30 x 1, 2^20+1 x 1, 2^31-1 x 1: refused without a crash (image and thumbnail)");
        put(JoinPath(dir, L"ok.png"), widePng(4096, 1));  // (IDAT holds no pixels: WIC may fail, but no crash)
        LoadItemImage(fileItem(JoinPath(dir, L"ok.png")), 0, &err);
        CHECK(!Image::Create(kMaxImageSide + 1, 1) && !Image::Create(1, kMaxImageSide + 1) && !Image::CreateDib(kMaxImageSide + 1, 1) &&
                  !Image::Create(1 << 16, (1 << 14) + 1) && Image::Create(kMaxImageSide, 1) != nullptr,
              "Image::Create: at most 2^20 a side and 2^30 pixels");

        // LZH: a level 0 header shorter than its fixed part (must not be read beyond the buffer); a stored
        // entry whose sizes differ (refused before anything is allocated)
        std::string lzh(64, '\0');
        lzh[0] = 5;
        memcpy(&lzh[2], "-lh5-", 5);
        put(JoinPath(dir, L"short.lzh"), lzh);
        std::vector<ArcEntry> ents;
        std::wstring e;
        CHECK(!NativeArchiveList(JoinPath(dir, L"short.lzh"), ents, &e) && !e.empty(), "LZH header shorter than 24 bytes: not an archive (%s)",
              N(e).c_str());
        {
            std::string h;  // level 0: size, sum, method, packed, original, time, attr, level, name, crc, data
            std::string name = "a.bin";
            std::string body = std::string("-lh0-", 5) + le(4, 4) + le(500u << 20, 4) + le(0, 4) + std::string("\x20\x00", 2) +
                               std::string(1, (char)name.size()) + name + le(0, 2);
            h = std::string(1, (char)body.size()) + std::string(1, '\0') + body + "DATA" + std::string(1, '\0');
            put(JoinPath(dir, L"stored.lzh"), h);
            std::vector<uint8_t> out;
            ents.clear();
            const bool listed = NativeArchiveList(JoinPath(dir, L"stored.lzh"), ents, &e);
            CHECK(listed && ents.size() == 1 && !NativeArchiveGet(JoinPath(dir, L"stored.lzh"), 0, out, &e) && out.empty(),
                  "LZH stored entry claiming 500 MB for 4 bytes: refused before allocating (%s)", N(e).c_str());
        }
        // ZIP: an entry claiming 500 MB for 15 packed bytes (deflate packs at most about 1032:1)
        {
            // (method 8: a deflate stream holding one stored block with the 10 bytes; miniz itself refuses
            // a method 0 entry whose two sizes differ)
            const std::string name = "big.bin", plain = "0123456789";
            const std::string data = std::string("\x01\x0a\x00\xf5\xff", 5) + plain;
            const uint32_t crc = crc32(plain);
            std::string local = le(0x04034b50, 4) + le(20, 2) + le(0, 2) + le(8, 2) + le(0, 4) + le(crc, 4) + le(data.size(), 4) +
                                le(500u << 20, 4) + le(name.size(), 2) + le(0, 2) + name + data;
            std::string cd = le(0x02014b50, 4) + le(20, 2) + le(20, 2) + le(0, 2) + le(8, 2) + le(0, 4) + le(crc, 4) + le(data.size(), 4) +
                             le(500u << 20, 4) + le(name.size(), 2) + le(0, 2) + le(0, 2) + le(0, 2) + le(0, 2) + le(0, 4) + le(0, 4) + name;
            std::string eocd = le(0x06054b50, 4) + le(0, 2) + le(0, 2) + le(1, 2) + le(1, 2) + le(cd.size(), 4) + le(local.size(), 4) + le(0, 2);
            put(JoinPath(dir, L"big.zip"), local + cd + eocd);
            std::vector<uint8_t> out;
            ents.clear();
            const bool listed = NativeArchiveList(JoinPath(dir, L"big.zip"), ents, &e);
            const uint64_t before = ImageMemoryUsed();
            CHECK(listed && ents.size() == 1 && !NativeArchiveGet(JoinPath(dir, L"big.zip"), ents[0].pos, out, &e) && out.capacity() < (1u << 20) &&
                      ImageMemoryUsed() == before,
                  "ZIP entry claiming 500 MB for 15 packed bytes: refused before allocating (%s)", N(e).c_str());
        }
        // thumbnails from a .spz are never larger than a thumbnail can be
        {
            ImagePtr big = Image::Create(5000, 16), small = Image::Create(200, 150);
            std::vector<uint8_t> jb, js;
            if (big) memset(big->px, 0x80, big->Bytes());
            if (small) memset(small->px, 0x40, small->Bytes());
            const bool enc = big && small && EncodeThumbJpeg(*big, jb) && EncodeThumbJpeg(*small, js);
            ImagePtr db = enc ? DecodeThumbBytes(jb) : nullptr, ds = enc ? DecodeThumbBytes(js) : nullptr;
            CHECK(enc && !db && ds && ds->w == 200 && ds->h == 150, ".spz thumbnail: 5000 x 16 refused, 200 x 150 decoded");
        }
        // a link put where the temporary .spz file goes is not written through
        {
            const std::wstring victim = JoinPath(dir, L"victim.txt"), spz = JoinPath(dir, L"_thumbnail.spz"), tmp = spz + L".tmp";
            put(victim, "keep me");
            DeleteFileW(tmp.c_str());
            if (CreateSymbolicLinkW(tmp.c_str(), victim.c_str(), 0)) {
                ThumbCacheFile tf;
                tf.thumb = 80;
                SaveThumbCache(spz, tf);
                std::vector<uint8_t> v;
                HANDLE f = CreateFileW(victim.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
                char b[16] = {0};
                DWORD n = 0;
                if (f != INVALID_HANDLE_VALUE) { ReadFile(f, b, sizeof b, &n, nullptr); CloseHandle(f); }
                CHECK(n == 7 && memcmp(b, "keep me", 7) == 0, "a symbolic link at _thumbnail.spz.tmp: the file it points to is untouched");
            } else {
                printf("       (symbolic links not available here: link test skipped)\n");
            }
            DeleteFileW(tmp.c_str());
            SetFileAttributesW(spz.c_str(), FILE_ATTRIBUTE_NORMAL);
            DeleteFileW(spz.c_str());
            DeleteFileW(victim.c_str());
        }
        // posted pointers: only the ones this process registered are taken
        {
            std::wstring* mine = new std::wstring(L"x");
            const LPARAM lp = RegisterPosted(mine);
            int stack = 0;
            CHECK(TakePosted((LPARAM)&stack) == nullptr && TakePosted(0) == nullptr && TakePosted(lp) == mine && TakePosted(lp) == nullptr,
                  "TakePosted: a foreign pointer is ignored, a registered one is taken once");
            delete mine;
        }
        // an INI too large to be read whole is left as it is (was rewritten from nothing: the settings were lost)
        {
            const Settings saved = g_settings;
            const std::wstring ini = JoinPath(ExeDir(), L"spiviewer64.ini");
            std::string big = "[Display]\r\nThumbSize=100\r\n";
            big += std::string((17u << 20), ';');
            put(ini, big);
            g_settings.Load();
            WIN32_FILE_ATTRIBUTE_DATA fa = {};
            GetFileAttributesExW(ini.c_str(), GetFileExInfoStandard, &fa);
            CHECK(fa.nFileSizeLow == big.size(), "17 MB INI: not rewritten (%lu bytes)", (unsigned long)fa.nFileSizeLow);
            DeleteFileW(ini.c_str());
            g_settings = saved;
        }
        for (const wchar_t* n : {L"ok.png", L"short.lzh", L"stored.lzh", L"big.zip"}) DeleteFileW(JoinPath(dir, n).c_str());
        for (uint32_t w : {1u << 30, (1u << 20) + 1, 0x7FFFFFFFu}) DeleteFileW(JoinPath(dir, L"wide_" + std::to_wstring(w) + L".png").c_str());
        RemoveDirectoryW(dir.c_str());
    }

    if (argc > 2) {
        printf("[8] memory beyond 4GB (64-bit)\n");
        std::vector<ImagePtr> keep;
        size_t total = 0;
        for (int i = 0; i < 92; i++) {
            ImagePtr x = LoadItemImage(find(L"photo_02.jpg"), 0, &err);
            if (!x) break;
            keep.push_back(x);
            total += x->Bytes();
        }
        printf("       held %zu images = %.2f GB\n", keep.size(), total / 1073741824.0);
        CHECK(total > (4ull << 30), "more than 4 GB of decoded images held at once");
    }
    printf("\nRESULT: %s (%d failures)\n", fails ? "FAILED" : "ALL PASSED", fails);
    return fails ? 1 : 0;
}
