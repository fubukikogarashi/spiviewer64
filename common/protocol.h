// spiviewer64 - viewer <-> spihost32 pipe protocol (shared by both sides)
//
// Every message is: Header (16 bytes) + payload (Header.len bytes).
// Requests use Header.code = command, responses use Header.code = status.
// Error responses carry a UTF-8 message as raw payload bytes.
#pragma once
#include <stdint.h>
#include <string.h>
#include <string>
#include <vector>
#include <windows.h>

namespace proto {

enum : uint32_t {
    CMD_LOAD_PLUGINS = 1,  // req: str dir            resp: u32 n, n * {u32 type, str file, str desc, u32 nf, nf * {str ext, str desc}}
    CMD_DECODE_FILE  = 2,  // req: str path           resp: u32 w, u32 h, w*h*4 bytes BGRA (top-down, opaque)
    CMD_DECODE_MEM   = 3,  // req: str nameHint, bytes resp: same as DECODE_FILE
    CMD_ARC_LIST     = 4,  // req: str path           resp: u32 n, n * {u32 pos, u32 size, u32 time, str name}
    CMD_ARC_GET      = 5,  // req: str path, u32 pos  resp: raw file bytes
    CMD_PING         = 6,
};

enum : uint32_t {
    ST_OK          = 0,
    ST_UNSUPPORTED = 1,
    ST_FAILED      = 2,
    ST_BADREQ      = 3,
};

enum : uint32_t { PT_IMAGE = 0, PT_ARCHIVE = 1 };

#pragma pack(push, 1)
struct Header {
    uint32_t code;
    uint32_t reserved;
    uint64_t len;
};
#pragma pack(pop)
static_assert(sizeof(Header) == 16, "Header size");

// Upper bound for any non-image payload (sanity check against stream corruption).
static const uint64_t kMaxPayload = 1024ull * 1024 * 1024;  // 1 GiB

struct Writer {
    std::vector<uint8_t> b;
    void put(const void* p, size_t n) {
        const uint8_t* q = static_cast<const uint8_t*>(p);
        b.insert(b.end(), q, q + n);
    }
    void u32(uint32_t v) { put(&v, 4); }
    void u64(uint64_t v) { put(&v, 8); }
    void str(const std::string& s) {
        u32(static_cast<uint32_t>(s.size()));
        put(s.data(), s.size());
    }
};

struct Reader {
    const uint8_t* p;
    size_t n;
    size_t i = 0;
    bool ok = true;
    Reader(const void* d, size_t len) : p(static_cast<const uint8_t*>(d)), n(len) {}
    bool get(void* d, size_t k) {
        if (!ok || n - i < k) { ok = false; memset(d, 0, k); return false; }
        memcpy(d, p + i, k);
        i += k;
        return true;
    }
    uint32_t u32() { uint32_t v; get(&v, 4); return v; }
    uint64_t u64() { uint64_t v; get(&v, 8); return v; }
    std::string str() {
        uint32_t l = u32();
        if (!ok || n - i < l) { ok = false; return std::string(); }
        std::string s(reinterpret_cast<const char*>(p + i), l);
        i += l;
        return s;
    }
    const uint8_t* rest(size_t& len) const { len = n - i; return p + i; }
};

static inline bool ReadAll(HANDLE h, void* buf, uint64_t n) {
    uint8_t* p = static_cast<uint8_t*>(buf);
    while (n > 0) {
        DWORD chunk = n > (64u << 20) ? (64u << 20) : static_cast<DWORD>(n);
        DWORD got = 0;
        if (!ReadFile(h, p, chunk, &got, nullptr) || got == 0) return false;
        p += got;
        n -= got;
    }
    return true;
}

static inline bool WriteAll(HANDLE h, const void* buf, uint64_t n) {
    const uint8_t* p = static_cast<const uint8_t*>(buf);
    while (n > 0) {
        DWORD chunk = n > (64u << 20) ? (64u << 20) : static_cast<DWORD>(n);
        DWORD put = 0;
        if (!WriteFile(h, p, chunk, &put, nullptr) || put == 0) return false;
        p += put;
        n -= put;
    }
    return true;
}

}  // namespace proto
