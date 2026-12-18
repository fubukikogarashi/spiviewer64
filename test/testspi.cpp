// Test Susie plug-ins for spiviewer64 verification.
//  IMAGE build (-DIMAGE): "00IN" reads *.tst  = "TSTIMG" u32 w u32 h + w*h RGB triplets (top-down)
//                         a file whose name contains "crash" makes GetPicture crash (crash-recovery test)
//  ARCHIVE build:         "00AM" reads *.tarc = "TSTARC" u32 n + n*{char name[64]; u32 off; u32 size} + data
#include <windows.h>
#include <string.h>
#include <stdint.h>
#pragma pack(push,1)
struct fileInfo { BYTE method[8]; DWORD position, compsize, filesize; LONG timestamp; char path[200]; char filename[200]; DWORD crc; };
#pragma pack(pop)

static bool ReadFileA(const char* name, LONG off, char** out, DWORD* len) {
    HANDLE f = CreateFileA(name, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, 0, 0);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD sz = GetFileSize(f, 0) - off; SetFilePointer(f, off, 0, FILE_BEGIN);
    *out = (char*)malloc(sz + 16); DWORD rd = 0; ReadFile(f, *out, sz, &rd, 0); CloseHandle(f); *len = rd; return true;
}

extern "C" {
#ifdef IMAGE
int WINAPI GetPluginInfo(int no, LPSTR buf, int len) {
#ifndef IMG_PATTERN
#define IMG_PATTERN "*.tst"  // -DIMG_PATTERN="\"*.tst;*.png;*.jpg\"" : a plug-in that also claims PNG / JPEG
#endif
    const char* s[] = {"00IN", "Test image plugin", IMG_PATTERN, "Test images"};
    if (no < 0 || no > 3) return 0; lstrcpynA(buf, s[no], len); return lstrlenA(buf);
}
int WINAPI IsSupported(LPCSTR name, DWORD dw) {
    if ((dw & 0xFFFF0000) == 0) return 0;
    return memcmp((const char*)dw, "TSTIMG", 6) == 0;
}
int WINAPI GetPicture(LPCSTR buf, LONG len, UINT flag, HANDLE* pInfo, HANDLE* pBm, FARPROC, LONG) {
    char* data; DWORD n; bool own = false;
    if ((flag & 7) == 0) {
        if (strstr(buf, "crash")) { *(volatile int*)0 = 1; }
        if (!ReadFileA(buf, len, &data, &n)) return 6; own = true;
    } else { data = (char*)buf; n = (DWORD)len; }
    if (n < 14 || memcmp(data, "TSTIMG", 6)) { if (own) free(data); return 2; }
    uint32_t w, h; memcpy(&w, data + 6, 4); memcpy(&h, data + 10, 4);
    DWORD stride = (w * 3 + 3) & ~3u;
    HLOCAL hi = LocalAlloc(LMEM_MOVEABLE | LMEM_ZEROINIT, sizeof(BITMAPINFOHEADER));
    HLOCAL hb = LocalAlloc(LMEM_MOVEABLE | LMEM_ZEROINIT, stride * h);
    BITMAPINFOHEADER* bi = (BITMAPINFOHEADER*)LocalLock(hi);
    bi->biSize = sizeof *bi; bi->biWidth = w; bi->biHeight = h; bi->biPlanes = 1; bi->biBitCount = 24;
    BYTE* bits = (BYTE*)LocalLock(hb);
    const BYTE* src = (const BYTE*)data + 14;
    for (uint32_t y = 0; y < h; y++)  // bottom-up DIB
        for (uint32_t x = 0; x < w; x++) {
            const BYTE* s = src + ((size_t)y * w + x) * 3; BYTE* d = bits + (size_t)(h - 1 - y) * stride + x * 3;
            d[0] = s[2]; d[1] = s[1]; d[2] = s[0];
        }
    LocalUnlock(hi); LocalUnlock(hb); *pInfo = hi; *pBm = hb; if (own) free(data); return 0;
}
int WINAPI GetPictureInfo(LPCSTR, LONG, UINT, void*) { return -1; }
int WINAPI GetPreview(LPCSTR, LONG, UINT, HANDLE*, HANDLE*, FARPROC, LONG) { return -1; }
#else
int WINAPI GetPluginInfo(int no, LPSTR buf, int len) {
#ifndef ARC_PATTERN
#define ARC_PATTERN "*.tarc"  // -DARC_PATTERN="\"*.zip;*.rar;*.tarc\"" : a plug-in that also claims ZIP / RAR
#endif
    const char* s[] = {"00AM", "Test archive plugin", ARC_PATTERN, "Test archives"};
    if (no < 0 || no > 3) return 0; lstrcpynA(buf, s[no], len); return lstrlenA(buf);
}
int WINAPI IsSupported(LPCSTR name, DWORD dw) {
    if ((dw & 0xFFFF0000) == 0) return 0;
    return memcmp((const char*)dw, "TSTARC", 6) == 0;
}
int WINAPI GetArchiveInfo(LPCSTR buf, LONG len, UINT flag, HLOCAL* lph) {
    char* data; DWORD n;
    if (!ReadFileA(buf, len, &data, &n)) return 6;
    uint32_t cnt; memcpy(&cnt, data + 6, 4);
    HLOCAL h = LocalAlloc(LMEM_MOVEABLE | LMEM_ZEROINIT, sizeof(fileInfo) * (cnt + 1));
    fileInfo* fi = (fileInfo*)LocalLock(h);
    for (uint32_t i = 0; i < cnt; i++) {
        const char* e = data + 10 + i * 72; uint32_t off, sz; memcpy(&off, e + 64, 4); memcpy(&sz, e + 68, 4);
        memcpy(fi[i].method, "store", 5); fi[i].timestamp = 1700000000 - (LONG)i * 1000; fi[i].position = 10 + i * 72; fi[i].compsize = sz; fi[i].filesize = sz;
        const char* slash = strrchr(e, '\\');
        if (slash) { memcpy(fi[i].path, e, slash - e + 1); strcpy(fi[i].filename, slash + 1); }
        else strcpy(fi[i].filename, e);
    }
    LocalUnlock(h); *lph = h; free(data); return 0;
}
int WINAPI GetFileInfo(LPCSTR, LONG, LPCSTR, UINT, fileInfo*) { return -1; }
int WINAPI GetFile(LPCSTR src, LONG len, LPSTR dest, UINT flag, FARPROC, LONG) {
    if ((flag & 0x700) != 0x100) return -1;
    char* data; DWORD n;
    if (!ReadFileA(src, 0, &data, &n)) return 6;
    const char* e = data + len; uint32_t off, sz; memcpy(&off, e + 64, 4); memcpy(&sz, e + 68, 4);
    HLOCAL h = LocalAlloc(LMEM_MOVEABLE, sz); memcpy(LocalLock(h), data + off, sz); LocalUnlock(h);
    *(HLOCAL*)dest = h; free(data); return 0;
}
#endif
}
