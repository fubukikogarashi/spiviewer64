#include "app.h"
#include "webp/decode.h"
#include "webp/demux.h"

static std::set<std::wstring> g_wicExt;
static const uint64_t kMaxPixels = kMaxImagePixels;  // 1G pixels (4 GiB) safety limit

// ---------------------------------------------------------------------------
// Extensions
// ---------------------------------------------------------------------------
void InitWicExtensions() {
    CP<IWICImagingFactory> f;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) {
        CP<IEnumUnknown> en;
        if (SUCCEEDED(f->CreateComponentEnumerator(WICDecoder, WICComponentEnumerateDefault, &en))) {
            IUnknown* u = nullptr;
            ULONG got = 0;
            while (en->Next(1, &u, &got) == S_OK && u) {
                CP<IWICBitmapCodecInfo> ci;
                if (SUCCEEDED(u->QueryInterface(IID_PPV_ARGS(&ci)))) {
                    UINT len = 0;
                    if (SUCCEEDED(ci->GetFileExtensions(0, nullptr, &len)) && len > 0) {
                        std::wstring s(len, L'\0');
                        if (SUCCEEDED(ci->GetFileExtensions(len, &s[0], &len))) {
                            s.resize(wcslen(s.c_str()));
                            size_t p = 0;
                            while (p <= s.size()) {
                                size_t e = s.find(L',', p);
                                if (e == std::wstring::npos) e = s.size();
                                std::wstring t = s.substr(p, e - p);
                                while (!t.empty() && (t.front() == L'.' || t.front() == L' ')) t.erase(t.begin());
                                if (!t.empty()) g_wicExt.insert(ToLower(t));
                                p = e + 1;
                            }
                        }
                    }
                }
                u->Release();
                u = nullptr;
            }
        }
    }
    const wchar_t* base[] = {L"jpg", L"jpeg", L"jpe", L"jfif", L"png", L"bmp", L"dib", L"gif", L"tif", L"tiff", L"ico"};
    for (const wchar_t* e : base) g_wicExt.insert(e);
}

bool IsWicExt(const std::wstring& ext) { return !ext.empty() && g_wicExt.count(ext) != 0; }
// built-in decoders: WebP (libwebp), cursors (.cur) and animated cursors (.ani)
// .cur / .ani / .ico: the largest image of the file (Windows' decoder alone shows the first one, often the smallest)
static bool IsCursorExt(const std::wstring& ext) { return ext == L"cur" || ext == L"ani" || ext == L"ico"; }
static bool IsBuiltinImageExt(const std::wstring& ext) { return ext == L"webp" || IsCursorExt(ext); }
// Read without a Susie plug-in: Windows' decoders (WIC) or the built-in WebP decoder.
static bool IsNativeImageExt(const std::wstring& ext) { return IsWicExt(ext) || IsBuiltinImageExt(ext); }
bool IsImageExt(const std::wstring& ext) { return !ext.empty() && (IsNativeImageExt(ext) || g_spi.IsImageExt(ext)); }
bool IsArchiveExt(const std::wstring& ext) { return !ext.empty() && (IsNativeArchiveExt(ext) || g_spi.IsArchiveExt(ext)); }

std::wstring OpenDialogPattern() {
    std::set<std::wstring> all(g_wicExt.begin(), g_wicExt.end());
    all.insert(L"webp");
    all.insert(L"cur");
    all.insert(L"ani");
    for (const auto& e : g_spi.AllExts()) all.insert(e);
    for (const wchar_t* e : {L"zip", L"cbz", L"rar", L"cbr", L"lzh", L"lha", L"lzs"}) all.insert(e);
    std::wstring s;
    for (const auto& e : all) {
        if (!s.empty()) s += L";";
        s += L"*." + e;
    }
    return s.empty() ? std::wstring(L"*.*") : s;
}

// ---------------------------------------------------------------------------
// WIC helpers
// ---------------------------------------------------------------------------
// Wraps an Image as an IWICBitmapSource without copying (32bppBGR).
class MemSource : public IWICBitmapSource {
public:
    explicit MemSource(const Image& img) : img_(img) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IWICBitmapSource) {
            *ppv = static_cast<IWICBitmapSource*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE GetSize(UINT* w, UINT* h) override {
        if (!w || !h) return E_POINTER;
        *w = (UINT)img_.w;
        *h = (UINT)img_.h;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPixelFormat(WICPixelFormatGUID* f) override {
        if (!f) return E_POINTER;
        *f = GUID_WICPixelFormat32bppBGR;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetResolution(double* x, double* y) override {
        if (!x || !y) return E_POINTER;
        *x = *y = 96.0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CopyPalette(IWICPalette*) override { return WINCODEC_ERR_PALETTEUNAVAILABLE; }
    HRESULT STDMETHODCALLTYPE CopyPixels(const WICRect* rc, UINT stride, UINT size, BYTE* buf) override {
        WICRect r = {0, 0, img_.w, img_.h};
        if (rc) r = *rc;
        if (r.X < 0 || r.Y < 0 || r.Width < 0 || r.Height < 0 || (int64_t)r.X + r.Width > img_.w ||
            (int64_t)r.Y + r.Height > img_.h)
            return E_INVALIDARG;
        if (!buf) return E_POINTER;
        UINT rowBytes = (UINT)r.Width * 4;
        if (stride < rowBytes) return E_INVALIDARG;
        if (r.Height > 0 && (uint64_t)stride * (r.Height - 1) + rowBytes > size) return E_INVALIDARG;
        for (int y = 0; y < r.Height; y++)
            memcpy(buf + (size_t)y * stride, img_.px + (size_t)(r.Y + y) * img_.w + r.X, rowBytes);
        return S_OK;
    }

private:
    virtual ~MemSource() = default;
    const Image& img_;
    std::atomic<ULONG> ref_{1};
};

static bool Factory(CP<IWICImagingFactory>& f) {
    return SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)));
}

// Thumbnail checkerboard (kCheckerBg): squares of `cell` pixels, light / slightly darker gray. 8 px squares
// line up with the 8x8 blocks of the JPEG in the .spz, so their edges stay clean.
static const int kCheckerCell = 8;
static const uint32_t kCheckerLight = 0xC8, kCheckerDark = 0xA4;

// Composites premultiplied BGRA onto bg (a color, or the checkerboard for kCheckerBg).
static void Composite(Image& im, COLORREF bg, int cell = kCheckerCell) {
    if (bg == kCheckerBg) {
        cell = std::max(1, cell);
        for (int y = 0; y < im.h; y++) {
            uint32_t* p = im.px + (size_t)y * im.w;
            for (int x = 0; x < im.w; x++) {
                uint32_t v = p[x];
                uint32_t a = v >> 24;
                if (a == 255) continue;
                uint32_t g = (((x / cell) + (y / cell)) & 1) ? kCheckerDark : kCheckerLight;
                uint32_t add = (g * (255 - a) + 127) / 255;
                uint32_t b = std::min<uint32_t>(255, (v & 0xFF) + add);
                uint32_t gg = std::min<uint32_t>(255, ((v >> 8) & 0xFF) + add);
                uint32_t r = std::min<uint32_t>(255, ((v >> 16) & 0xFF) + add);
                p[x] = 0xFF000000u | (r << 16) | (gg << 8) | b;
            }
        }
        return;
    }
    const uint32_t br = GetRValue(bg), bgc = GetGValue(bg), bb = GetBValue(bg);
    const size_t n = (size_t)im.w * im.h;
    uint32_t* p = im.px;
    for (size_t i = 0; i < n; i++) {
        uint32_t v = p[i];
        uint32_t a = v >> 24;
        if (a == 255) continue;
        uint32_t ia = 255 - a;
        uint32_t b = (v & 0xFF) + (bb * ia + 127) / 255;
        uint32_t g = ((v >> 8) & 0xFF) + (bgc * ia + 127) / 255;
        uint32_t r = ((v >> 16) & 0xFF) + (br * ia + 127) / 255;
        if (b > 255) b = 255;
        if (g > 255) g = 255;
        if (r > 255) r = 255;
        p[i] = 0xFF000000u | (r << 16) | (g << 8) | b;
    }
}

// Pulls a bitmap source into a new Image (premultiplied BGRA composited onto bg).
// cell: checkerboard square size (larger when the image is reduced afterwards).
static ImagePtr SourceToImage(IWICImagingFactory* f, IWICBitmapSource* src, COLORREF bg, int cell = kCheckerCell) {
    CP<IWICFormatConverter> conv;
    if (FAILED(f->CreateFormatConverter(&conv))) return nullptr;
    if (FAILED(conv->Initialize(src, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                WICBitmapPaletteTypeCustom)))
        return nullptr;
    UINT w = 0, h = 0;
    // (each side at most kMaxImageSide: the stride w * 4 below stays far below 2^32)
    if (FAILED(conv->GetSize(&w, &h)) || !ImageSizeOk(w, h)) return nullptr;
    ImagePtr img = Image::Create((int)w, (int)h);
    if (!img) return nullptr;
    const UINT stride = w * 4;
    UINT band = (UINT)std::max<uint64_t>(1, (256ull << 20) / stride);
    for (UINT y = 0; y < h; y += band) {
        UINT hh = std::min(band, h - y);
        WICRect rc = {0, (INT)y, (INT)w, (INT)hh};
        if (FAILED(conv->CopyPixels(&rc, stride, stride * hh, (BYTE*)(img->px + (size_t)y * w)))) return nullptr;
    }
    Composite(*img, bg, cell);
    return img;
}

static void FitSize(UINT w, UINT h, int maxSide, UINT& tw, UINT& th) {
    double s = std::min(1.0, (double)maxSide / (double)std::max(w, h));
    tw = std::max<UINT>(1, (UINT)(w * s + 0.5));
    th = std::max<UINT>(1, (UINT)(h * s + 0.5));
}

static ImagePtr FrameToThumb(IWICImagingFactory* f, IWICBitmapSource* frame, int maxSide, COLORREF bg) {
    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || !w || !h) return nullptr;
    UINT tw, th;
    FitSize(w, h, maxSide, tw, th);
    if (tw == w && th == h) return SourceToImage(f, frame, bg);
    {
        CP<IWICBitmapScaler> sc;
        if (SUCCEEDED(f->CreateBitmapScaler(&sc)) &&
            SUCCEEDED(sc->Initialize(frame, tw, th, WICBitmapInterpolationModeFant))) {
            ImagePtr r = SourceToImage(f, sc, bg);
            if (r) return r;
        }
    }
    ImagePtr full = SourceToImage(f, frame, bg, kCheckerCell * (int)w / (int)std::max<UINT>(1, tw));
    return full ? ScaleImage(*full, (int)tw, (int)th) : nullptr;
}

static ImagePtr DecodeWic(IWICImagingFactory* f, IWICBitmapDecoder* dec, int thumbSide, COLORREF bg) {
    CP<IWICBitmapFrameDecode> frame;
    UINT w = 0, h = 0;
    // a size no image may have is refused before any pixel is asked for (also for thumbnails, which are
    // scaled from the frame while it is read)
    if (FAILED(dec->GetFrame(0, &frame)) || FAILED(frame->GetSize(&w, &h)) || !ImageSizeOk(w, h)) return nullptr;
    return thumbSide > 0 ? FrameToThumb(f, frame, thumbSide, bg) : SourceToImage(f, frame, bg);
}

static ImagePtr WicFile(const std::wstring& path, int thumbSide, COLORREF bg) {
    CP<IWICImagingFactory> f;
    if (!Factory(f)) return nullptr;
    CP<IWICBitmapDecoder> dec;
    if (FAILED(f->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)))
        return nullptr;
    return DecodeWic(f, dec, thumbSide, bg);
}

static ImagePtr WicMem(const std::vector<uint8_t>& data, int thumbSide, COLORREF bg) {
    if (data.empty() || data.size() > 0xFFFFFFFFull) return nullptr;
    CP<IWICImagingFactory> f;
    if (!Factory(f)) return nullptr;
    CP<IWICStream> st;
    if (FAILED(f->CreateStream(&st))) return nullptr;
    if (FAILED(st->InitializeFromMemory(const_cast<BYTE*>(data.data()), (DWORD)data.size()))) return nullptr;
    CP<IWICBitmapDecoder> dec;
    if (FAILED(f->CreateDecoderFromStream(st, nullptr, WICDecodeMetadataCacheOnDemand, &dec))) return nullptr;
    return DecodeWic(f, dec, thumbSide, bg);
}

// ---------------------------------------------------------------------------
// WebP (built-in libwebp): still images, and the first frame of animated ones
// ---------------------------------------------------------------------------
static bool IsWebpData(const uint8_t* p, size_t n) {
    return n >= 12 && memcmp(p, "RIFF", 4) == 0 && memcmp(p + 8, "WEBP", 4) == 0;
}

static ImagePtr WebpMem(const uint8_t* data, size_t size, int thumbSide, COLORREF bg) {
    if (!IsWebpData(data, size)) return nullptr;
    WebPBitstreamFeatures ft;
    if (WebPGetFeatures(data, size, &ft) != VP8_STATUS_OK) return nullptr;
    if (ft.width <= 0 || ft.height <= 0 || !ImageSizeOk((uint64_t)ft.width, (uint64_t)ft.height)) return nullptr;
    ImagePtr img;
    if (ft.has_animation) {
        WebPAnimDecoderOptions opt;
        if (!WebPAnimDecoderOptionsInit(&opt)) return nullptr;
        opt.color_mode = MODE_bgrA;  // premultiplied BGRA, like the other decoders
        opt.use_threads = 0;
        WebPData wd = {data, size};
        WebPAnimDecoder* dec = WebPAnimDecoderNew(&wd, &opt);
        if (!dec) return nullptr;
        WebPAnimInfo info;
        uint8_t* buf = nullptr;
        int ts = 0;
        if (WebPAnimDecoderGetInfo(dec, &info) && info.canvas_width > 0 && info.canvas_height > 0 &&
            ImageSizeOk(info.canvas_width, info.canvas_height) && WebPAnimDecoderGetNext(dec, &buf, &ts) && buf) {
            img = Image::Create((int)info.canvas_width, (int)info.canvas_height);
            if (img) memcpy(img->px, buf, img->Bytes());
        }
        WebPAnimDecoderDelete(dec);
        if (!img) return nullptr;
        UINT tw = (UINT)img->w, th = (UINT)img->h;
        if (thumbSide > 0) FitSize((UINT)img->w, (UINT)img->h, thumbSide, tw, th);
        Composite(*img, bg, kCheckerCell * img->w / (int)std::max<UINT>(1, tw));  // squares keep their size after reducing
        if ((int)tw != img->w || (int)th != img->h) img = ScaleImage(*img, (int)tw, (int)th);
        return img;
    }
    WebPDecoderConfig cfg;
    if (!WebPInitDecoderConfig(&cfg)) return nullptr;
    int w = ft.width, h = ft.height;
    if (thumbSide > 0) {  // thumbnails: let libwebp scale while decoding
        UINT tw, th;
        FitSize((UINT)w, (UINT)h, thumbSide, tw, th);
        if ((int)tw != w || (int)th != h) {
            cfg.options.use_scaling = 1;
            cfg.options.scaled_width = (int)tw;
            cfg.options.scaled_height = (int)th;
            w = (int)tw;
            h = (int)th;
        }
    }
    img = Image::Create(w, h);
    if (!img) return nullptr;
    cfg.output.colorspace = MODE_bgrA;
    cfg.output.is_external_memory = 1;
    cfg.output.u.RGBA.rgba = (uint8_t*)img->px;
    cfg.output.u.RGBA.stride = w * 4;
    cfg.output.u.RGBA.size = img->Bytes();
    VP8StatusCode st = WebPDecode(data, size, &cfg);
    WebPFreeDecBuffer(&cfg.output);
    if (st != VP8_STATUS_OK) return nullptr;
    Composite(*img, bg);
    return img;
}

static ImagePtr WebpFile(const std::wstring& path, int thumbSide, COLORREF bg) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return nullptr;
    LARGE_INTEGER sz;
    std::vector<uint8_t> data;
    bool ok = GetFileSizeEx(f, &sz) && sz.QuadPart >= 12 && sz.QuadPart <= (1ll << 30);
    if (ok) {
        try {
            data.resize((size_t)sz.QuadPart);
        } catch (...) {
            ok = false;
        }
    }
    size_t got = 0;
    while (ok && got < data.size()) {
        DWORD n = 0;
        if (!ReadFile(f, data.data() + got, (DWORD)std::min<size_t>(data.size() - got, 64u << 20), &n, nullptr) || !n)
            ok = false;
        got += n;
    }
    CloseHandle(f);
    return ok ? WebpMem(data.data(), data.size(), thumbSide, bg) : nullptr;
}

// ---------------------------------------------------------------------------
// Public
// ---------------------------------------------------------------------------
ImagePtr ScaleImage(const Image& src, int w, int h) {
    if (w <= 0 || h <= 0 || !src.px) return nullptr;
    CP<IWICImagingFactory> f;
    if (!Factory(f)) return nullptr;
    MemSource* ms = new MemSource(src);
    CP<IWICBitmapScaler> sc;
    ImagePtr r;
    if (SUCCEEDED(f->CreateBitmapScaler(&sc)) &&
        SUCCEEDED(sc->Initialize(ms, (UINT)w, (UINT)h, WICBitmapInterpolationModeFant)))
        r = SourceToImage(f, sc, RGB(0, 0, 0));
    sc.Reset();
    ms->Release();
    return r;
}

ImagePtr MakeDibImage(const ImagePtr& src) {
    if (!src) return nullptr;
    if (src->dib) return src;
    ImagePtr d = Image::CreateDib(src->w, src->h);
    if (!d) return nullptr;
    memcpy(d->px, src->px, src->Bytes());
    return d;
}

// ---------------------------------------------------------------------------
// Cursors (.cur) and animated cursors (.ani), built in
// ---------------------------------------------------------------------------
static uint32_t U32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint16_t U16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }

bool IsCursorData(const uint8_t* p, size_t n) {  // ICONDIR: reserved 0, type 1 (icon) / 2 (cursor), count
    if (n < 6 || U16(p) != 0 || (U16(p + 2) != 1 && U16(p + 2) != 2)) return false;
    const size_t cnt = U16(p + 4);
    return cnt > 0 && n >= 6 + 16 * cnt;
}

bool IsAniData(const uint8_t* p, size_t n) { return n >= 12 && memcmp(p, "RIFF", 4) == 0 && memcmp(p + 8, "ACON", 4) == 0; }

// The largest image of a .cur / .ico (premultiplied BGRA; transparent pixels 0). A cursor is read by
// Windows' icon decoder: its header is turned into an icon's (type 1; the hotspot fields become planes
// and bit count).
ImagePtr DecodeCursorImage(const uint8_t* p, size_t n) {
    if (!IsCursorData(p, n) || n > 0x7FFFFFFF) return nullptr;
    std::vector<uint8_t> d(p, p + n);
    d[2] = 1;
    const int cnt = U16(p + 4);
    for (int i = 0; i < cnt; i++) {
        uint8_t* e = d.data() + 6 + 16 * i;
        const uint32_t off = U32(e + 12);
        uint16_t bits = 32;
        if ((uint64_t)off + 16 <= n && memcmp(p + off, "\x89PNG", 4) != 0) bits = U16(p + off + 14);  // BITMAPINFOHEADER.biBitCount
        e[4] = 1;
        e[5] = 0;
        e[6] = (uint8_t)bits;
        e[7] = (uint8_t)(bits >> 8);
    }
    CP<IWICImagingFactory> f;
    CP<IWICStream> st;
    CP<IWICBitmapDecoder> dec;
    UINT frames = 0;
    if (!Factory(f) || FAILED(f->CreateStream(&st)) || FAILED(st->InitializeFromMemory(d.data(), (DWORD)d.size())) ||
        FAILED(f->CreateDecoderFromStream(st, nullptr, WICDecodeMetadataCacheOnDemand, &dec)) || FAILED(dec->GetFrameCount(&frames)) ||
        frames == 0)
        return nullptr;
    UINT best = 0;
    uint64_t bestArea = 0;
    for (UINT i = 0; i < frames; i++) {  // the largest image (the first of equal ones)
        CP<IWICBitmapFrameDecode> fr;
        UINT w = 0, h = 0;
        if (SUCCEEDED(dec->GetFrame(i, &fr)) && SUCCEEDED(fr->GetSize(&w, &h)) && (uint64_t)w * h > bestArea) {
            bestArea = (uint64_t)w * h;
            best = i;
        }
    }
    CP<IWICBitmapFrameDecode> fr;
    CP<IWICFormatConverter> conv;
    UINT w = 0, h = 0;
    if (!bestArea || bestArea > kMaxPixels || FAILED(dec->GetFrame(best, &fr)) || FAILED(fr->GetSize(&w, &h)) ||
        !ImageSizeOk(w, h) || (uint64_t)w * h * 4 > 0xFFFFFFFFull ||  // (CopyPixels takes the buffer size as a UINT)
        FAILED(f->CreateFormatConverter(&conv)) ||
        FAILED(conv->Initialize(fr, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)))
        return nullptr;
    ImagePtr img = Image::Create((int)w, (int)h);
    if (!img || FAILED(conv->CopyPixels(nullptr, w * 4, w * 4 * h, (BYTE*)img->px))) return nullptr;
    return img;
}

// RIFF "ACON": "anih" header, optional "rate" (1/60 s per step) and "seq " (frame of each step), and
// LIST "fram" with one "icon" chunk (a .cur / .ico) per frame.
struct AniInfo {
    std::vector<std::pair<size_t, size_t>> icons;  // offset / size of each frame's icon
    std::vector<uint32_t> seq, rate;               // per step
    int steps = 0;
};

static bool ParseAni(const uint8_t* p, size_t n, AniInfo& a) {
    if (!IsAniData(p, n)) return false;
    const size_t end = std::min<size_t>(n, 8 + (size_t)U32(p + 4));
    uint32_t nFrames = 0, nSteps = 0, dispRate = 0, flags = 0;
    bool haveHeader = false;
    for (size_t pos = 12; pos + 8 <= end;) {
        const uint32_t sz = U32(p + pos + 4);
        const size_t body = pos + 8;
        if (sz > end - body) break;  // cut off
        if (memcmp(p + pos, "anih", 4) == 0 && sz >= 36) {
            nFrames = U32(p + body + 4);
            nSteps = U32(p + body + 8);
            dispRate = U32(p + body + 28);
            flags = U32(p + body + 32);
            haveHeader = true;
        } else if (memcmp(p + pos, "rate", 4) == 0) {
            for (uint32_t k = 0; k + 4 <= sz && a.rate.size() < 100000; k += 4) a.rate.push_back(U32(p + body + k));
        } else if (memcmp(p + pos, "seq ", 4) == 0) {
            for (uint32_t k = 0; k + 4 <= sz && a.seq.size() < 100000; k += 4) a.seq.push_back(U32(p + body + k));
        } else if (memcmp(p + pos, "LIST", 4) == 0 && sz >= 4 && memcmp(p + body, "fram", 4) == 0) {
            for (size_t q = body + 4; q + 8 <= body + sz;) {
                const uint32_t isz = U32(p + q + 4);
                if (isz > body + sz - (q + 8)) break;
                if (memcmp(p + q, "icon", 4) == 0) a.icons.push_back({q + 8, isz});
                q += 8 + isz + (isz & 1);
            }
        }
        pos = body + sz + (sz & 1);
    }
    if (!haveHeader || !(flags & 1) || a.icons.empty()) return false;  // flag 1: the frames are icons (not raw bitmaps)
    (void)nFrames;
    const int steps = (int)std::min<size_t>(100000, nSteps ? nSteps : a.icons.size());
    if (a.seq.size() < (size_t)steps) {  // no (or a short) sequence: the frames in order
        a.seq.resize(steps);
        for (int i = 0; i < steps; i++) a.seq[i] = (uint32_t)(i % a.icons.size());
    }
    for (uint32_t& v : a.seq)
        if (v >= a.icons.size()) v = 0;
    a.rate.resize(std::max<size_t>(a.rate.size(), (size_t)steps), dispRate);
    a.steps = steps;
    return steps > 0;
}

static ImagePtr AniStepImage(const uint8_t* p, const AniInfo& a, int step) {
    const auto& ic = a.icons[a.seq[step]];
    return DecodeCursorImage(p + ic.first, ic.second);
}

// A still .cur / .ani (the first step of an animated one), composited onto bg; for thumbnails scaled down.
static ImagePtr CursorMem(const uint8_t* p, size_t n, int thumbSide, COLORREF bg) {
    ImagePtr img;
    if (IsAniData(p, n)) {
        AniInfo a;
        if (ParseAni(p, n, a)) img = AniStepImage(p, a, 0);
    } else {
        img = DecodeCursorImage(p, n);
    }
    if (!img) return nullptr;
    Composite(*img, bg);
    if (thumbSide > 0) {
        UINT tw, th;
        FitSize((UINT)img->w, (UINT)img->h, thumbSide, tw, th);
        if ((int)tw != img->w || (int)th != img->h) img = ScaleImage(*img, (int)tw, (int)th);
    }
    return img;
}

// ---------------------------------------------------------------------------
// Animations of image windows: GIF and ANI
// ---------------------------------------------------------------------------
ImageAnim::~ImageAnim() {
    if (accounted_) ReleaseImageMemory(accounted_);
}

class GifAnim : public ImageAnim {
public:
    ~GifAnim() override {
        dec_.Reset();
        st_.Reset();
        f_.Reset();
    }
    bool Open() override;
    bool Render(int frame, Image& out, COLORREF bg) override;
private:
    bool Compose(int i);
    CP<IWICImagingFactory> f_;
    CP<IWICStream> st_;
    CP<IWICBitmapDecoder> dec_;
    ImagePtr canvas_, saved_;  // premultiplied BGRA (transparent = 0); saved_: before a "to previous" frame
    int disposal_ = 0;         // of the current frame
    RECT rect_ = {};           // of the current frame on the canvas
};

// ANI: every step is a whole picture (no composing): decoded when it is shown, drawn centered.
class AniAnim : public ImageAnim {
public:
    bool Open() override {
        if (!ParseAni(data_.data(), data_.size(), info_) || info_.steps < 2) return false;  // one step: a still cursor
        ImagePtr first = AniStepImage(data_.data(), info_, 0);
        if (!first) return false;
        w_ = first->w;
        h_ = first->h;
        frames_ = info_.steps;
        plays_ = 0;  // an animated cursor repeats forever
        return true;
    }
    bool Render(int frame, Image& out, COLORREF bg) override {
        if (out.w != w_ || out.h != h_ || frame < 0 || frame >= frames_) return false;
        ImagePtr im = AniStepImage(data_.data(), info_, frame);
        if (!im) return false;
        memset(out.px, 0, out.Bytes());
        const int ox = (w_ - im->w) / 2, oy = (h_ - im->h) / 2;  // a frame of another size: centered (and cut)
        for (int y = 0; y < im->h; y++) {
            const int dy = oy + y;
            if (dy < 0 || dy >= h_) continue;
            for (int x = 0; x < im->w; x++) {
                const int dx = ox + x;
                if (dx >= 0 && dx < w_) out.px[(size_t)dy * w_ + dx] = im->px[(size_t)y * im->w + x];
            }
        }
        Composite(out, bg);
        const uint32_t j = info_.rate[frame];
        delay_ = (int)((std::max<uint32_t>(1, std::min<uint32_t>(j, 60 * 60)) * 1000 + 30) / 60);  // 1/60 s units
        cur_ = frame;
        return true;
    }
private:
    AniInfo info_;
};

// The bytes of an item (a file, or an entry of an archive). reserve: the file's size is counted as image
// memory before it is read (false, nothing read: over [Memory] LimitMB); the caller releases it.
static bool ReadItemBytes(const Item& it, std::vector<uint8_t>& data, bool reserve = false) {
    if (it.inArchive) {
        std::wstring e;
        const bool got = it.nativeArc ? NativeArchiveGet(it.archive, it.pos, data, &e) : g_spi.ArchiveGet(it.archive, it.pos, data, &e);
        if (got && reserve && !ReserveImageMemory(data.size())) {
            data.clear();
            data.shrink_to_fit();
            return false;
        }
        return got;
    }
    HANDLE f = CreateFileW(it.path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz;
    bool ok = GetFileSizeEx(f, &sz) && sz.QuadPart >= 6 && sz.QuadPart < 0x7FFFFFFF;
    bool reserved = false;
    if (ok && reserve) ok = reserved = ReserveImageMemory((uint64_t)sz.QuadPart);
    if (ok) {
        try {
            data.resize((size_t)sz.QuadPart);
        } catch (...) {  // out of memory
            ok = false;
        }
        size_t got = 0;
        while (ok && got < data.size()) {
            DWORD n = 0;
            if (!ReadFile(f, data.data() + got, (DWORD)std::min<size_t>(data.size() - got, 64u << 20), &n, nullptr) || !n)
                ok = false;
            got += n;
        }
    }
    CloseHandle(f);
    if (!ok) {
        if (reserved) ReleaseImageMemory((uint64_t)sz.QuadPart);
        data.clear();
        data.shrink_to_fit();
    }
    return ok;
}

std::unique_ptr<ImageAnim> ImageAnim::Read(const Item& it) {
    std::vector<uint8_t> data;
    // counted as image memory from the start (a GIF over [Memory] LimitMB is not read, it stays still)
    if (!ReadItemBytes(it, data, true)) return nullptr;
    const uint64_t counted = data.size();
    std::unique_ptr<ImageAnim> a;
    if (data.size() >= 12 && data.size() <= 0xFFFFFFFFull) {
        if (memcmp(data.data(), "GIF8", 4) == 0) a.reset(new GifAnim());
        else if (IsAniData(data.data(), data.size())) a.reset(new AniAnim());
    }
    if (!a) {
        ReleaseImageMemory(counted);
        return nullptr;
    }
    a->accounted_ = counted;
    a->data_ = std::move(data);
    return a;
}

static int MetaInt(IWICMetadataQueryReader* q, const wchar_t* name, int def) {
    PROPVARIANT v;
    PropVariantInit(&v);
    int r = def;
    if (q && SUCCEEDED(q->GetMetadataByName(name, &v))) {
        switch (v.vt) {
            case VT_UI1: r = v.bVal; break;
            case VT_UI2: r = v.uiVal; break;
            case VT_UI4: r = (int)v.ulVal; break;
            case VT_I2: r = v.iVal; break;
            case VT_I4: r = v.lVal; break;
            case VT_BOOL: r = v.boolVal ? 1 : 0; break;
        }
    }
    PropVariantClear(&v);
    return r;
}

bool GifAnim::Open() {
    if (!Factory(f_) || FAILED(f_->CreateStream(&st_)) ||
        FAILED(st_->InitializeFromMemory(data_.data(), (DWORD)data_.size())) ||
        FAILED(f_->CreateDecoderFromStream(st_, nullptr, WICDecodeMetadataCacheOnDemand, &dec_)))
        return false;
    GUID fmt = {};
    UINT n = 0;
    if (FAILED(dec_->GetContainerFormat(&fmt)) || fmt != GUID_ContainerFormatGif || FAILED(dec_->GetFrameCount(&n)) || n < 2)
        return false;
    frames_ = (int)n;
    CP<IWICMetadataQueryReader> q;
    dec_->GetMetadataQueryReader(&q);
    w_ = MetaInt(q, L"/logscrdesc/Width", 0);
    h_ = MetaInt(q, L"/logscrdesc/Height", 0);
    if (w_ <= 0 || h_ <= 0) {  // no logical screen size: the size of the first frame
        CP<IWICBitmapFrameDecode> fr;
        UINT fw = 0, fh = 0;
        if (FAILED(dec_->GetFrame(0, &fr)) || FAILED(fr->GetSize(&fw, &fh))) return false;
        w_ = (int)fw;
        h_ = (int)fh;
    }
    if (!ImageSizeOk((uint64_t)std::max(0, w_), (uint64_t)std::max(0, h_))) return false;
    // NETSCAPE2.0 loop count: 0 = forever, n = played n + 1 times; no such block: played once
    plays_ = 1;
    if (q) {
        PROPVARIANT app, d;
        PropVariantInit(&app);
        PropVariantInit(&d);
        if (SUCCEEDED(q->GetMetadataByName(L"/appext/Application", &app)) && app.vt == (VT_UI1 | VT_VECTOR) &&
            app.caub.cElems == 11 && (memcmp(app.caub.pElems, "NETSCAPE2.0", 11) == 0 || memcmp(app.caub.pElems, "ANIMEXTS1.0", 11) == 0) &&
            SUCCEEDED(q->GetMetadataByName(L"/appext/Data", &d)) && d.vt == (VT_UI1 | VT_VECTOR) && d.caub.cElems >= 4 &&
            d.caub.pElems[1] == 1) {
            const int loops = d.caub.pElems[2] | (d.caub.pElems[3] << 8);
            plays_ = loops == 0 ? 0 : loops + 1;
        }
        PropVariantClear(&app);
        PropVariantClear(&d);
    }
    canvas_ = Image::Create(w_, h_);  // (plain memory: SetAllocateDib is off on this thread)
    return canvas_ != nullptr;
}

// Puts frame i onto the canvas (after disposing of the frame before it as that frame asks).
bool GifAnim::Compose(int i) {
    uint32_t* cv = canvas_->px;
    if (i == 0) {
        memset(cv, 0, canvas_->Bytes());  // starts transparent (the background shows through)
        saved_.reset();
    } else if (disposal_ == 2) {  // "restore to background": that frame's area becomes transparent again
        for (int y = std::max<LONG>(0, rect_.top); y < std::min<LONG>(h_, rect_.bottom); y++)
            for (int x = std::max<LONG>(0, rect_.left); x < std::min<LONG>(w_, rect_.right); x++) cv[(size_t)y * w_ + x] = 0;
    } else if (disposal_ == 3 && saved_) {  // "restore to previous"
        memcpy(cv, saved_->px, canvas_->Bytes());
    }
    CP<IWICBitmapFrameDecode> fr;
    if (FAILED(dec_->GetFrame((UINT)i, &fr))) return false;
    CP<IWICMetadataQueryReader> q;
    fr->GetMetadataQueryReader(&q);
    UINT fw = 0, fh = 0;
    fr->GetSize(&fw, &fh);
    const int left = MetaInt(q, L"/imgdesc/Left", 0), top = MetaInt(q, L"/imgdesc/Top", 0);
    disposal_ = MetaInt(q, L"/grctlext/Disposal", 0);
    const int d = MetaInt(q, L"/grctlext/Delay", 10);  // 1/100 s
    delay_ = d <= 1 ? 100 : d * 10;  // 0 / 10 ms: 100 ms (as web browsers do)
    rect_ = RECT{left, top, left + (int)fw, top + (int)fh};
    if (disposal_ == 3) {  // keep the canvas as it is before this frame
        if (!saved_) saved_ = Image::Create(w_, h_);
        if (saved_) memcpy(saved_->px, cv, canvas_->Bytes());
    }
    if (!fw || !fh) return true;
    CP<IWICFormatConverter> conv;
    if (FAILED(f_->CreateFormatConverter(&conv)) ||
        FAILED(conv->Initialize(fr, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)))
        return false;
    std::vector<uint32_t> row(fw);
    for (UINT y = 0; y < fh; y++) {
        const int cy = top + (int)y;
        if (cy < 0 || cy >= h_) continue;
        WICRect rc = {0, (INT)y, (INT)fw, 1};
        if (FAILED(conv->CopyPixels(&rc, fw * 4, fw * 4, (BYTE*)row.data()))) return false;
        uint32_t* dst = cv + (size_t)cy * w_;
        for (UINT x = 0; x < fw; x++) {
            const int cx = left + (int)x;
            if (cx >= 0 && cx < w_ && (row[x] >> 24)) dst[cx] = row[x];  // transparent pixels leave what is there
        }
    }
    return true;
}

bool GifAnim::Render(int frame, Image& out, COLORREF bg) {
    if (!canvas_ || out.w != w_ || out.h != h_ || frame < 0 || frame >= frames_) return false;
    if (frame != 0 && frame != cur_ + 1) return false;  // frames are composed in order
    if (!Compose(frame)) return false;
    cur_ = frame;
    memcpy(out.px, canvas_->px, canvas_->Bytes());
    Composite(out, bg);
    return true;
}

static ImagePtr LoadItemCommonImpl(const Item& it, int thumbSide, COLORREF bg, std::wstring* err);

static ImagePtr LoadItemCommon(const Item& it, int thumbSide, COLORREF bg, std::wstring* err) {
    ClearMemoryLimitHit();
    ImagePtr img = LoadItemCommonImpl(it, thumbSide, bg, err);
    if (!img && MemoryLimitHit() && err)
        *err = TF("err.mem_limit", {std::to_wstring(g_settings.memLimitMB)});
    return img;
}

// A PNG / JPEG etc. that Windows (WIC) cannot read is most likely broken: say so instead of
// "no plug-in for this format" (the plug-ins were only a fallback).
static std::wstring FailureMessage(const std::wstring& ext, const std::wstring& pluginErr) {
    const bool unsupported = pluginErr.empty() || pluginErr == T("host.no_image_plugin");
    if (IsNativeImageExt(ext) && unsupported) return T("err.image_broken");
    return pluginErr.empty() ? T("err.image") : pluginErr;
}

static ImagePtr LoadItemCommonImpl(const Item& it, int thumbSide, COLORREF bg, std::wstring* err) {
    std::wstring e;
    const std::wstring ext = ExtOf(it.name);
    // Order: a Susie plug-in loaded at start-up that claims this extension (also for PNG / JPEG /
    // BMP / GIF / TIFF / WebP ...) first, then the built-in WebP decoder (WebP data only), then
    // Windows' own decoders (WIC). Without such a plug-in: built-in / WIC first, then any image
    // plug-in (they also check the file contents).
    const bool pluginFirst = g_spi.IsImageExt(ext);
    auto viaPlugin = [&](ImagePtr img) -> ImagePtr {
        if (img && thumbSide > 0) {
            UINT tw, th;
            FitSize((UINT)img->w, (UINT)img->h, thumbSide, tw, th);
            if ((int)tw != img->w || (int)th != img->h) img = ScaleImage(*img, (int)tw, (int)th);
        }
        return img;
    };
    if (!it.inArchive) {
        if (pluginFirst || (!IsNativeImageExt(ext) && g_spi.HasImagePlugins())) {
            if (ImagePtr img = viaPlugin(g_spi.DecodeFile(it.path, &e))) return img;
        }
        if (ext == L"webp") {
            if (ImagePtr img = WebpFile(it.path, thumbSide, bg)) return img;
            if (MemoryLimitHit()) return nullptr;
        } else if (IsCursorExt(ext)) {
            std::vector<uint8_t> d;
            if (ReadItemBytes(it, d)) {
                if (ImagePtr img = CursorMem(d.data(), d.size(), thumbSide, bg)) return img;
                if (MemoryLimitHit()) return nullptr;
            }
        }
        if (ImagePtr img = WicFile(it.path, thumbSide, bg)) return img;
        if (!pluginFirst && IsNativeImageExt(ext) && g_spi.HasImagePlugins()) {
            if (ImagePtr img = viaPlugin(g_spi.DecodeFile(it.path, &e))) return img;
        }
        if (err) *err = FailureMessage(ext, e);
        return nullptr;
    }

    std::vector<uint8_t> data;
    bool got = it.nativeArc ? NativeArchiveGet(it.archive, it.pos, data, &e) : g_spi.ArchiveGet(it.archive, it.pos, data, &e);
    if (!got) {
        if (err) *err = e;
        return nullptr;
    }
    if (pluginFirst) {
        if (ImagePtr img = viaPlugin(g_spi.DecodeMem(it.name, data.data(), data.size(), &e))) return img;
    }
    if (IsWebpData(data.data(), data.size())) {
        if (ImagePtr img = WebpMem(data.data(), data.size(), thumbSide, bg)) return img;
        if (MemoryLimitHit()) return nullptr;
    }
    if (IsCursorExt(ext) && (IsCursorData(data.data(), data.size()) || IsAniData(data.data(), data.size()))) {
        if (ImagePtr img = CursorMem(data.data(), data.size(), thumbSide, bg)) return img;
        if (MemoryLimitHit()) return nullptr;
    }
    if (ImagePtr img = WicMem(data, thumbSide, bg)) return img;
    if (!pluginFirst && g_spi.HasImagePlugins()) {
        if (ImagePtr img = viaPlugin(g_spi.DecodeMem(it.name, data.data(), data.size(), &e))) return img;
    }
    if (err) *err = FailureMessage(ext, e);
    return nullptr;
}

ImagePtr LoadItemImage(const Item& it, COLORREF bg, std::wstring* err) { return LoadItemCommon(it, 0, bg, err); }

ImagePtr LoadItemThumb(const Item& it, int maxSide, COLORREF bg, std::wstring* err) {
    return LoadItemCommon(it, std::max(16, maxSide), bg, err);
}

// ---------------------------------------------------------------------------
// Thumbnail cache encoding (JPEG in memory)
// ---------------------------------------------------------------------------
bool EncodeThumbJpeg(const Image& im, std::vector<uint8_t>& out) {
    out.clear();
    if (!im.px || im.w <= 0 || im.h <= 0) return false;
    CP<IWICImagingFactory> f;
    if (!Factory(f)) return false;
    IStream* st = SHCreateMemStream(nullptr, 0);
    if (!st) return false;
    bool ok = false;
    {
        CP<IWICBitmapEncoder> enc;
        CP<IWICBitmapFrameEncode> fr;
        CP<IPropertyBag2> props;
        if (SUCCEEDED(f->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &enc)) &&
            SUCCEEDED(enc->Initialize(st, WICBitmapEncoderNoCache)) && SUCCEEDED(enc->CreateNewFrame(&fr, &props))) {
            PROPBAG2 opt = {};
            opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
            VARIANT v;
            VariantInit(&v);
            v.vt = VT_R4;
            v.fltVal = 0.9f;
            props->Write(1, &opt, &v);
            WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
            MemSource* ms = new MemSource(im);
            if (SUCCEEDED(fr->Initialize(props)) && SUCCEEDED(fr->SetSize((UINT)im.w, (UINT)im.h)) &&
                SUCCEEDED(fr->SetPixelFormat(&fmt)) && SUCCEEDED(fr->WriteSource(ms, nullptr)) &&
                SUCCEEDED(fr->Commit()) && SUCCEEDED(enc->Commit())) {
                STATSTG ss = {};
                if (SUCCEEDED(st->Stat(&ss, STATFLAG_NONAME)) && ss.cbSize.QuadPart > 0 && ss.cbSize.QuadPart < (64u << 20)) {
                    out.resize((size_t)ss.cbSize.QuadPart);
                    LARGE_INTEGER zero = {};
                    ULONG got = 0;
                    st->Seek(zero, STREAM_SEEK_SET, nullptr);
                    ok = SUCCEEDED(st->Read(out.data(), (ULONG)out.size(), &got)) && got == out.size();
                }
            }
            ms->Release();
        }
    }
    st->Release();
    if (!ok) out.clear();
    return ok;
}

// A thumbnail from a .spz (a file anybody may have put into the folder): nothing larger than a thumbnail
// can be (kThumbSizeMax at 400 % scaling, with room) is decoded.
ImagePtr DecodeThumbBytes(const std::vector<uint8_t>& data) {
    if (data.empty() || data.size() > (64u << 20)) return nullptr;
    CP<IWICImagingFactory> f;
    CP<IWICStream> st;
    CP<IWICBitmapDecoder> dec;
    CP<IWICBitmapFrameDecode> fr;
    UINT w = 0, h = 0;
    const UINT kMaxSide = (UINT)kThumbSizeMax * 8;
    if (!Factory(f) || FAILED(f->CreateStream(&st)) ||
        FAILED(st->InitializeFromMemory(const_cast<BYTE*>(data.data()), (DWORD)data.size())) ||
        FAILED(f->CreateDecoderFromStream(st, nullptr, WICDecodeMetadataCacheOnDemand, &dec)) || FAILED(dec->GetFrame(0, &fr)) ||
        FAILED(fr->GetSize(&w, &h)) || !w || !h || w > kMaxSide || h > kMaxSide)
        return nullptr;
    return SourceToImage(f, fr, RGB(0, 0, 0));
}
