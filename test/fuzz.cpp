// Mutation fuzzing of the file readers (runs under Wine): every seed file is damaged many times (bytes
// changed, runs of 0x00 / 0xFF, large numbers written into the headers, cut off, parts doubled) and read
// again by the same functions spiviewer64 uses. A crash or a hang stops the run (the last file names the case).
//   fuzz.exe <work folder> <rounds per seed> <seed file> ...
// LZH / LZS / ZIP / CBZ / RAR: listed and every entry extracted; .spz: LoadThumbCache and every JPEG decoded;
// .txt: a localization file; anything else: decoded as an image (full size and thumbnail) and, for GIF /
// ANI, every frame rendered.
#include "../viewer/app.h"
#include <stdio.h>
HINSTANCE g_hInst;
HFONT g_uiFont;
HICON g_appIcon;

static uint64_t g_rng = 0x9E3779B97F4A7C15ull;
static uint32_t Rnd() {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return (uint32_t)g_rng;
}

static bool ReadAllBytes(const std::wstring& p, std::vector<uint8_t>& out) {
    HANDLE f = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz;
    GetFileSizeEx(f, &sz);
    out.resize((size_t)sz.QuadPart);
    DWORD got = 0;
    BOOL ok = ReadFile(f, out.data(), (DWORD)out.size(), &got, nullptr);
    CloseHandle(f);
    return ok && got == out.size();
}

static void WriteAllBytes(const std::wstring& p, const std::vector<uint8_t>& d) {
    HANDLE f = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    DWORD put = 0;
    if (!d.empty()) WriteFile(f, d.data(), (DWORD)d.size(), &put, nullptr);
    CloseHandle(f);
}

static void Mutate(std::vector<uint8_t>& d) {
    if (d.empty()) d.push_back(0);
    const int n = 1 + (int)(Rnd() % 8);
    for (int k = 0; k < n; k++) {
        const size_t at = (Rnd() % 4 == 0) ? Rnd() % std::min<size_t>(d.size(), 64) : Rnd() % d.size();  // headers more often
        switch (Rnd() % 8) {
            case 0: d[at] ^= (uint8_t)(1u << (Rnd() % 8)); break;
            case 1: d[at] = (uint8_t)Rnd(); break;
            case 2: {  // a large or special number
                static const uint32_t v[] = {0, 1, 0x7F, 0x80, 0xFF, 0xFFFF, 0x7FFFFFFF, 0x80000000u, 0xFFFFFFFFu, 0x10000, 0x40000000};
                const uint32_t x = v[Rnd() % (sizeof v / sizeof v[0])];
                for (int i = 0; i < 4 && at + i < d.size(); i++) d[at + i] = (uint8_t)(x >> (8 * i));
                break;
            }
            case 3: {  // a run of 00 / FF
                const size_t len = std::min<size_t>(d.size() - at, 1 + Rnd() % 64);
                memset(&d[at], (Rnd() & 1) ? 0xFF : 0x00, len);
                break;
            }
            case 4: d.resize(std::max<size_t>(1, at)); break;  // cut off
            case 5: {  // a part doubled
                const size_t len = std::min<size_t>(d.size() - at, 1 + Rnd() % 256);
                std::vector<uint8_t> part(d.begin() + at, d.begin() + at + len);
                d.insert(d.begin() + at, part.begin(), part.end());
                break;
            }
            case 6: d.erase(d.begin() + at, d.begin() + std::min(d.size(), at + 1 + Rnd() % 16)); if (d.empty()) d.push_back(0); break;
            default: d[at] = (uint8_t)(d[at] + 1 - (Rnd() & 2)); break;
        }
    }
}

static void Exercise(const std::wstring& path, const std::wstring& ext) {
    std::wstring err;
    if (ext == L"lzh" || ext == L"lzs" || ext == L"zip" || ext == L"cbz" || ext == L"rar") {
        std::vector<ArcEntry> ents;
        if (!NativeArchiveList(path, ents, &err)) return;
        for (size_t i = 0; i < ents.size() && i < 64; i++) {
            std::vector<uint8_t> out;
            NativeArchiveGet(path, ents[i].pos, out, &err);
        }
        return;
    }
    if (ext == L"spz") {
        ThumbCacheFile f;
        if (!LoadThumbCache(path, f)) return;
        for (size_t i = 0; i < f.entries.size() && i < 64; i++) DecodeThumbBytes(f.entries[i].data);
        return;
    }
    if (ext == L"txt") {
        LangInit(path);
        TF("err.mem_limit", {L"1"});
        TN("status.files", 3);
        FormatFileTime(132000000000000000ull);
        LangInit(L"");
        return;
    }
    Item it;
    it.path = path;
    it.name = FileNameOf(path);
    LoadItemImage(it, RGB(0, 0, 0), &err);
    LoadItemThumb(it, 96, kCheckerBg, &err);
    std::unique_ptr<ImageAnim> a = ImageAnim::Read(it);
    if (a && a->Open()) {
        ImagePtr canvas = Image::Create(a->Width(), a->Height());
        for (int fr = 0; canvas && fr < a->Frames() && fr < 200; fr++)
            if (!a->Render(fr, *canvas, RGB(0, 0, 0))) break;
    }
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 4) return 2;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    InitWicExtensions();
    const std::wstring work = argv[1];
    const int rounds = _wtoi(argv[2]);
    CreateDirectoryW(work.c_str(), nullptr);
    int done = 0;
    for (int s = 3; s < argc; s++) {
        std::vector<uint8_t> seed;
        if (!ReadAllBytes(argv[s], seed)) { printf("cannot read seed %d\n", s); continue; }
        const std::wstring ext = ExtOf(argv[s]);
        const DWORD t0 = GetTickCount();
        for (int r = 0; r < rounds; r++) {
            std::vector<uint8_t> d = seed;
            Mutate(d);
            // a new name each time (the archive readers keep parsed archives by path, size and time)
            const std::wstring p = JoinPath(work, L"f" + std::to_wstring(s) + L"_" + std::to_wstring(r) + L"." + ext);
            WriteAllBytes(p, d);
            printf("%s\r", WToU8(FileNameOf(p)).c_str());
            Exercise(p, ext);
            DeleteFileW(p.c_str());
            done++;
        }
        printf("seed %-28s %d cases, %lu ms\n", WToU8(FileNameOf(argv[s])).c_str(), rounds, GetTickCount() - t0);
        fflush(stdout);
    }
    printf("FUZZ DONE: %d cases, no crash\n", done);
    return 0;
}
