// Built-in LZH (LHA) reading: header levels 0 / 1 / 2 / 3 and every LHA / LArc method:
//   -lh0- / -lz4-                 stored
//   -lh1-                         4KB dictionary, adaptive Huffman codes, fixed position codes (LHarc 1.x)
//   -lh2-                         8KB dictionary, adaptive Huffman codes for codes and positions
//   -lh3-                         8KB dictionary, static Huffman codes (blocks)
//   -lh4- / -lh5- / -lh6- / -lh7- 4 / 8 / 32 / 64KB dictionary, static Huffman codes (blocks)
//   -lhx-                         the same with a dictionary of up to 512KB (UNLHA32 extension)
//   -lzs- / -lz5-                 LArc: plain LZSS, 2KB / 4KB dictionary
//   -lhd-                         directory (skipped)
// The decoders follow the publicly documented LHA algorithms (ar002 / LHarc / LHa for UNIX).
#include "app.h"
#include <list>

namespace {

const uint64_t kMaxEntry = 1024ull * 1024 * 1024;
const size_t kMaxEntries = 1000000;  // entries listed of one archive

// ---------------------------------------------------------------------------
// CRC-16 (as used by LHA: poly 0xA001, reflected, init 0)
// ---------------------------------------------------------------------------
struct Crc16Table {
    uint16_t t[256];
    Crc16Table() {
        for (int i = 0; i < 256; i++) {
            uint16_t r = (uint16_t)i;
            for (int k = 0; k < 8; k++) r = (r & 1) ? (uint16_t)((r >> 1) ^ 0xA001) : (uint16_t)(r >> 1);
            t[i] = r;
        }
    }
};

uint16_t Crc16(const uint8_t* p, size_t n) {
    static const Crc16Table tab;  // thread-safe one-time initialization (thumbnail workers run in parallel)
    const uint16_t* table = tab.t;
    uint16_t c = 0;
    for (size_t i = 0; i < n; i++) c = (uint16_t)(table[(c ^ p[i]) & 0xFF] ^ (c >> 8));
    return c;
}

// ---------------------------------------------------------------------------
// Bit input and canonical Huffman tables shared by the decoders
// ---------------------------------------------------------------------------
class HuffBits {
public:
    HuffBits(const uint8_t* in, size_t inLen) : in_(in), inLen_(inLen) {}

protected:
    static const int kMaxNodes = 2 * 510 - 1;

    // bit input: bitbuf_ holds the next 16 bits
    void FillBuf(int n) {
        bitbuf_ = (uint16_t)(bitbuf_ << n);
        while (n > bitcount_) {
            n -= bitcount_;
            bitbuf_ |= (uint16_t)(subbuf_ << n);
            subbuf_ = inPos_ < inLen_ ? in_[inPos_++] : 0;
            bitcount_ = 8;
        }
        bitcount_ -= n;
        bitbuf_ |= (uint16_t)(subbuf_ >> bitcount_);
    }
    unsigned GetBits(int n) {
        if (n == 0) return 0;
        if (n < 0 || n > 16) { bad_ = true; return 0; }  // (only 1..16 bits are ever valid)
        unsigned x = bitbuf_ >> (16 - n);
        FillBuf(n);
        return x;
    }
    int GetBit() {
        int b = bitbuf_ >> 15;
        FillBuf(1);
        return b;
    }

    // Decoding table for code lengths bitlen[0 .. nchar-1] (canonical codes); longer codes continue in
    // left_ / right_.
    void MakeTable(int nchar, const uint8_t* bitlen, int tablebits, uint16_t* table) {
        uint32_t count[17] = {0}, weight[17], start[18];
        for (int i = 0; i < nchar; i++) {
            if (bitlen[i] > 16) { bad_ = true; return; }
            count[bitlen[i]]++;
        }
        start[1] = 0;
        for (int i = 1; i <= 16; i++) start[i + 1] = start[i] + (count[i] << (16 - i));
        if (start[17] != (1u << 16)) { bad_ = true; return; }
        int jutbits = 16 - tablebits;
        int i;
        for (i = 1; i <= tablebits; i++) {
            start[i] >>= jutbits;
            weight[i] = 1u << (tablebits - i);
        }
        for (; i <= 16; i++) weight[i] = 1u << (16 - i);
        uint32_t k = start[tablebits + 1] >> jutbits;
        uint32_t lim = 1u << tablebits;
        while (k < lim) table[k++] = 0;
        int avail = nchar;
        uint32_t mask = 1u << (15 - tablebits);
        for (int ch = 0; ch < nchar; ch++) {
            int len = bitlen[ch];
            if (len == 0) continue;
            uint32_t nextcode = start[len] + weight[len];
            if (len <= tablebits) {
                if (nextcode > lim) { bad_ = true; return; }
                for (uint32_t j = start[len]; j < nextcode; j++) table[j] = (uint16_t)ch;
            } else {
                uint32_t kk = start[len];
                uint16_t* p = &table[kk >> jutbits];
                for (int n = len - tablebits; n > 0; n--) {
                    if (*p == 0) {
                        if (avail >= kMaxNodes) { bad_ = true; return; }
                        right_[avail] = left_[avail] = 0;
                        *p = (uint16_t)avail++;
                    }
                    p = (kk & mask) ? &right_[*p] : &left_[*p];
                    kk <<= 1;
                }
                *p = (uint16_t)ch;
            }
            start[len] = nextcode;
        }
    }
    // Looks up a code: table of `tablebits` bits, longer codes through left_ / right_.
    int LookUp(const uint16_t* table, int tablebits, int nchar, const uint8_t* len) {
        int j = table[bitbuf_ >> (16 - tablebits)];
        if (j >= nchar) {
            uint16_t mask = (uint16_t)(1u << (15 - tablebits));
            do {
                j = (bitbuf_ & mask) ? right_[j] : left_[j];
                mask >>= 1;
            } while (j >= nchar && mask);
            if (j >= nchar) { bad_ = true; return 0; }
        }
        FillBuf(len[j]);
        return j;
    }

    const uint8_t* in_;
    size_t inLen_, inPos_ = 0;
    uint16_t bitbuf_ = 0;
    uint8_t subbuf_ = 0;
    int bitcount_ = 0;
    bool bad_ = false;
    uint16_t left_[kMaxNodes] = {0}, right_[kMaxNodes] = {0};
};

// ---------------------------------------------------------------------------
// -lh4- .. -lh7- / -lhx- decoder
// ---------------------------------------------------------------------------
class LhDecoder : public HuffBits {
public:
    // lhark: the -lh7- of the DOS tool LHARK (other length / distance codes, see LharkLength)
    LhDecoder(const uint8_t* in, size_t inLen, int dicbit, bool lhark = false) : HuffBits(in, inLen), lhark_(lhark) {
        np_ = dicbit + 1;
        pbit_ = dicbit <= 13 ? 4 : 5;  // lh4/lh5: 4, lh6/lh7/lhx: 5
        if (dicbit > 16) np_ = 31;  // -lhx-: up to 31 distance codes (5-bit count)
        if (lhark) {
            np_ = 63;
            pbit_ = 6;
        }
    }

    bool Decode(uint8_t* out, size_t outLen) {
        FillBuf(16);
        size_t pos = 0;
        while (pos < outLen) {
            int c = DecodeC();
            if (bad_) return false;
            if (c < 256) {
                out[pos++] = (uint8_t)c;
            } else {
                size_t len = lhark_ ? LharkLength(c) : (size_t)(c - 256 + 3);
                size_t dist = (size_t)DecodeP() + 1;
                if (bad_) return false;
                for (size_t k = 0; k < len && pos < outLen; k++, pos++)
                    out[pos] = dist <= pos ? out[pos - dist] : (uint8_t)' ';  // initial dictionary is spaces
            }
        }
        return !bad_;
    }

private:
    static const int NC = 510, NT = 19, CBIT = 9, TBIT = 5, NPT = 0x80;

    void ReadPtLen(int nn, int nbit, int special) {
        int n = (int)GetBits(nbit);
        if (n == 0) {
            int c = (int)GetBits(nbit);
            for (int i = 0; i < nn; i++) ptLen_[i] = 0;
            for (int i = 0; i < 256; i++) ptTable_[i] = (uint16_t)c;
            return;
        }
        if (n > nn) { bad_ = true; return; }
        int i = 0;
        while (i < n) {
            int c = bitbuf_ >> 13;
            if (c == 7) {
                uint16_t mask = 1u << 12;
                while (mask & bitbuf_) {
                    mask >>= 1;
                    c++;
                    if (c > 16) { bad_ = true; return; }
                }
            }
            FillBuf(c < 7 ? 3 : c - 3);
            ptLen_[i++] = (uint8_t)c;
            if (i == special) {
                int z = (int)GetBits(2);
                while (--z >= 0 && i < nn) ptLen_[i++] = 0;
            }
        }
        while (i < nn) ptLen_[i++] = 0;
        MakeTable(nn, ptLen_, 8, ptTable_);
    }

    void ReadCLen() {
        int n = (int)GetBits(CBIT);
        if (n == 0) {
            int c = (int)GetBits(CBIT);
            for (int i = 0; i < NC; i++) cLen_[i] = 0;
            for (int i = 0; i < 4096; i++) cTable_[i] = (uint16_t)c;
            return;
        }
        if (n > NC) { bad_ = true; return; }
        int i = 0;
        while (i < n) {
            int c = ptTable_[bitbuf_ >> 8];
            if (c >= NT) {
                uint16_t mask = 1u << 7;
                do {
                    c = (bitbuf_ & mask) ? right_[c] : left_[c];
                    mask >>= 1;
                } while (c >= NT && mask);
                if (c >= NT) { bad_ = true; return; }
            }
            FillBuf(ptLen_[c]);
            if (c <= 2) {
                if (c == 0) c = 1;
                else if (c == 1) c = (int)GetBits(4) + 3;
                else c = (int)GetBits(CBIT) + 20;
                while (--c >= 0 && i < NC) cLen_[i++] = 0;
            } else {
                cLen_[i++] = (uint8_t)(c - 2);
            }
        }
        while (i < NC) cLen_[i++] = 0;
        MakeTable(NC, cLen_, 12, cTable_);
    }

    int DecodeC() {
        if (blocksize_ == 0) {
            blocksize_ = GetBits(16);
            ReadPtLen(NT, TBIT, 3);
            if (!bad_) ReadCLen();
            if (!bad_) ReadPtLen(np_, pbit_, -1);
            if (bad_ || blocksize_ == 0) { bad_ = true; return 0; }
        }
        blocksize_--;
        int j = cTable_[bitbuf_ >> 4];
        if (j >= NC) {
            uint16_t mask = 1u << 3;
            do {
                j = (bitbuf_ & mask) ? right_[j] : left_[j];
                mask >>= 1;
            } while (j >= NC && mask);
            if (j >= NC) { bad_ = true; return 0; }
        }
        FillBuf(cLen_[j]);
        return j;
    }

    unsigned DecodeP() {
        int j = ptTable_[bitbuf_ >> 8];
        if (j >= np_) {
            uint16_t mask = 1u << 7;
            do {
                j = (bitbuf_ & mask) ? right_[j] : left_[j];
                mask >>= 1;
            } while (j >= np_ && mask);
            if (j >= np_) { bad_ = true; return 0; }
        }
        FillBuf(ptLen_[j]);
        if (lhark_) {
            if (j < 4) return (unsigned)j;
            int nb = (j - 2) / 2;
            if (nb > 16) { bad_ = true; return 0; }  // (distances of LHARK need at most 16 extra bits)
            return ((2u + (unsigned)(j % 2)) << nb) + GetBits(nb);
        }
        if (j == 0) return 0;
        if (j - 1 > 16) {  // -lhx- (long distances): more than 16 extra bits
            unsigned hi = GetBits(j - 1 - 16);
            return (1u << (j - 1)) + (hi << 16) + GetBits(16);
        }
        return (1u << (j - 1)) + GetBits(j - 1);
    }
    size_t LharkLength(int c) {
        if (c < 264) return (size_t)(c - 256 + 3);
        if (c < 288) {
            int nb = (c - 260) / 4;
            return (((size_t)4 + (size_t)(c % 4)) << nb) + GetBits(nb) + 3;
        }
        return 514;
    }

    bool lhark_;
    int np_, pbit_;
    unsigned blocksize_ = 0;
    uint8_t cLen_[NC] = {0}, ptLen_[NPT] = {0};
    uint16_t cTable_[4096] = {0}, ptTable_[256] = {0};
};

// ---------------------------------------------------------------------------
// -lh1- / -lh2- / -lh3- / -lzs- / -lz5- decoder (older methods).
// They share the LHA sliding-dictionary loop: a code below 256 is a literal byte, a larger code is a
// match whose distance comes from a separate position code. The dictionary starts filled with spaces
// (-lz5-: a fixed pattern), and a match may copy from that initial content.
// ---------------------------------------------------------------------------
class OldLhDecoder : public HuffBits {
public:
    enum Method { LH1, LH2, LH3, LZS, LZ5 };

    OldLhDecoder(const uint8_t* in, size_t inLen, Method m) : HuffBits(in, inLen), m_(m) {}

    bool Decode(uint8_t* out, size_t outLen) {
        const int dicbit = m_ == LZS ? 11 : (m_ == LH1 || m_ == LZ5) ? 12 : 13;
        const unsigned dicsiz = 1u << dicbit, mask = dicsiz - 1;
        std::vector<uint8_t> dtext(dicsiz, (uint8_t)' ');
        int adjust = 256 - 3;  // THRESHOLD = 3
        switch (m_) {
            case LH1:  // codes 0..313 (lengths 3..60), position: 6 bits through fixed codes + 6 bits
                StartDynC(314, 60);
                np_ = 64;
                ReadyMade(kFixedLh1);
                MakeTable(np_, ptLen_, 8, ptTable_);
                break;
            case LH2:
                StartDynC(286, 256);
                StartDynP(13);
                break;
            case LH3:
                np_ = 128;
                break;
            case LZS:
                adjust = 256 - 2;
                break;
            case LZ5:  // as LArc: the 18 bytes just before the start position are zero
                memset(&dtext[0], 0, 18);
                for (int i = 0; i < 256; i++) memset(&dtext[i * 13 + 18], i, 13);
                for (int i = 0; i < 256; i++) dtext[256 * 13 + 18 + i] = (uint8_t)i;
                for (int i = 0; i < 256; i++) dtext[256 * 13 + 256 + 18 + i] = (uint8_t)(255 - i);
                memset(&dtext[256 * 13 + 512 + 18], 0, 128);
                memset(&dtext[256 * 13 + 512 + 128 + 18], ' ', 128 - 18);
                break;
        }
        if (bad_) return false;
        if (m_ != LZ5) FillBuf(16);
        uint64_t count = 0;
        unsigned loc = 0;
        while (count < outLen) {
            int c = DecodeC();
            if (bad_) return false;
            if (c < 256) {
                dtext[loc] = (uint8_t)c;
                loc = (loc + 1) & mask;
                out[count++] = (uint8_t)c;
                continue;
            }
            const int len = c - adjust;
            if (len <= 0) return false;
            const unsigned off = DecodeP(count, loc) + 1;
            if (bad_) return false;
            const unsigned from = (loc - off) & mask;
            for (int i = 0; i < len && count < outLen; i++) {
                uint8_t b = dtext[(from + i) & mask];
                dtext[loc] = b;
                loc = (loc + 1) & mask;
                out[count++] = b;
            }
        }
        return !bad_;
    }

private:
    // ---- codes ----
    int DecodeC() {
        switch (m_) {
            case LH1:
            case LH2: return DecodeCDyn();
            case LH3: return DecodeCSt0();
            case LZS:
                if (GetBits(1)) return (int)GetBits(8);
                matchpos_ = GetBits(11);
                return (int)GetBits(4) + 0x100;
            case LZ5: {
                if (flagcnt_ == 0) {
                    flagcnt_ = 8;
                    flag_ = NextByte();
                }
                flagcnt_--;
                int c = NextByte();
                if ((flag_ & 1) == 0) {
                    matchpos_ = (unsigned)c;
                    c = NextByte();
                    matchpos_ += (unsigned)(c & 0xF0) << 4;
                    c = (c & 0x0F) + 0x100;
                }
                flag_ >>= 1;
                return c;
            }
        }
        return 0;
    }
    // position: distance - 1
    unsigned DecodeP(uint64_t count, unsigned loc) {
        switch (m_) {
            case LH1:
            case LH3: return DecodePSt0();
            case LH2: return DecodePDyn(count);
            case LZS: return (loc - matchpos_ - 18) & 0x7FF;
            case LZ5: return (loc - matchpos_ - 19) & 0xFFF;
        }
        return 0;
    }
    int NextByte() {
        if (inPos_ >= inLen_) { bad_ = true; return 0; }
        return in_[inPos_++];
    }

    // ---- static position codes (-lh1- / -lh3-) ----
    // Fixed code lengths as "the length grows by one at these symbols", starting at the first value.
    static constexpr int kFixedLh1[] = {3, 0x01, 0x04, 0x0C, 0x18, 0x30, 0};
    static constexpr int kFixedLh3[] = {2, 0x01, 0x01, 0x03, 0x06, 0x0D, 0x1F, 0x4E, 0};
    void ReadyMade(const int* tbl) {
        int j = *tbl++;
        for (int i = 0; i < np_; i++) {
            while (*tbl == i) {
                j++;
                tbl++;
            }
            ptLen_[i] = (uint8_t)j;
        }
    }
    unsigned DecodePSt0() {
        int j = LookUp(ptTable_, 8, np_, ptLen_);
        return ((unsigned)j << 6) + GetBits(6);
    }

    // ---- static codes (-lh3-) ----
    static const int N1 = 286;  // codes; the last one is followed by 8 extra bits
    int DecodeCSt0() {
        if (blocksize_ == 0) {
            blocksize_ = GetBits(16);
            ReadTreeC();
            bool special = false;
            if (GetBits(1)) special = ReadTreeP();
            else ReadyMade(kFixedLh3);
            if (!special) MakeTable(np_, ptLen_, 8, ptTable_);
            if (bad_) return 0;
        }
        blocksize_--;
        int j = LookUp(cTable_, 12, N1, cLen_);
        if (j == N1 - 1) j += (int)GetBits(8);
        return j;
    }
    void ReadTreeC() {
        int i = 0;
        while (i < N1) {
            cLen_[i] = GetBits(1) ? (uint8_t)(GetBits(4) + 1) : 0;
            if (++i == 3 && cLen_[0] == 1 && cLen_[1] == 1 && cLen_[2] == 1) {  // a single code
                int c = (int)GetBits(9);
                for (int k = 0; k < N1; k++) cLen_[k] = 0;
                for (int k = 0; k < 4096; k++) cTable_[k] = (uint16_t)c;
                return;
            }
        }
        MakeTable(N1, cLen_, 12, cTable_);
    }
    bool ReadTreeP() {  // returns true for the "single code" form (table already filled)
        int i = 0;
        while (i < np_) {
            ptLen_[i] = (uint8_t)GetBits(4);
            if (++i == 3 && ptLen_[0] == 1 && ptLen_[1] == 1 && ptLen_[2] == 1) {
                int c = (int)GetBits(13 - 6);
                for (int k = 0; k < np_; k++) ptLen_[k] = 0;
                for (int k = 0; k < 256; k++) ptTable_[k] = (uint16_t)c;
                return true;
            }
        }
        return false;
    }

    // ---- adaptive Huffman codes (-lh1- / -lh2-) ----
    // One array holds two trees: the codes (root ROOT_C) and, for -lh2-, the positions (root ROOT_P).
    // Nodes are kept in order of decreasing frequency; a node's children are child[i] and child[i] - 1,
    // a negative child is a leaf (~symbol). Nodes of equal frequency form a "block" whose first node
    // (edge) is swapped with a node before its frequency is raised, which keeps the order.
    static const int N_CHAR = 256 + 60 - 3 + 1;  // 314
    static const int TREESIZE_C = N_CHAR * 2, TREESIZE_P = 128 * 2, TREESIZE = TREESIZE_C + TREESIZE_P;
    static const int ROOT_C = 0, ROOT_P = TREESIZE_C;

    void StartDynC(int nmax, int maxmatch) {
        nmax_ = nmax;
        n1_ = (nmax >= 256 + maxmatch - 3 + 1) ? 512 : nmax - 1;  // n1_: code followed by 8 extra bits
        for (int i = 0; i < TREESIZE_C; i++) {
            stock_[i] = (int16_t)i;
            block_[i] = 0;
        }
        int i, j;
        for (i = 0, j = nmax * 2 - 2; i < nmax; i++, j--) {
            freq_[j] = 1;
            child_[j] = (int16_t)~i;
            snode_[i] = (int16_t)j;
            block_[j] = 1;
        }
        avail_ = 2;
        edge_[1] = (int16_t)(nmax - 1);
        i = nmax * 2 - 2;
        while (j >= 0) {
            unsigned f = freq_[j] = (uint16_t)(freq_[i] + freq_[i - 1]);
            child_[j] = (int16_t)i;
            parent_[i] = parent_[i - 1] = (int16_t)j;
            if (f == freq_[j + 1]) edge_[block_[j] = block_[j + 1]] = (int16_t)j;
            else edge_[block_[j] = NewBlock()] = (int16_t)j;
            i -= 2;
            j--;
        }
    }
    void StartDynP(int dicbit) {
        freq_[ROOT_P] = 1;
        child_[ROOT_P] = (int16_t)~N_CHAR;
        snode_[N_CHAR] = ROOT_P;
        edge_[block_[ROOT_P] = NewBlock()] = ROOT_P;
        mostP_ = ROOT_P;
        totalP_ = 0;
        nn_ = 1u << dicbit;
        nextcount_ = 64;
    }
    int16_t NewBlock() {
        if (avail_ >= TREESIZE) { bad_ = true; return 0; }
        return stock_[avail_++];
    }
    void FreeBlock(int16_t b) {
        if (avail_ > 0) stock_[--avail_] = b;
    }

    static bool InTree(int i) { return i >= 1 && i < TREESIZE; }  // a node other than ROOT_C
    // Halves the frequencies of the leaves in [start, end) and rebuilds that tree.
    void Reconst(int start, int end) {
        int i, j, k, l, b = 0;
        unsigned f, g;
        for (i = j = start; i < end; i++) {
            if ((k = child_[i]) < 0) {
                freq_[j] = (uint16_t)((freq_[i] + 1) / 2);
                child_[j] = (int16_t)k;
                j++;
            }
            if (edge_[b = block_[i]] == i) FreeBlock((int16_t)b);
        }
        j--;
        i = end - 1;
        l = end - 2;
        while (i >= start) {
            while (i >= l) {
                freq_[i] = freq_[j];
                child_[i] = child_[j];
                i--;
                j--;
            }
            if (l < start || l + 1 >= TREESIZE) { bad_ = true; return; }
            f = (unsigned)freq_[l] + freq_[l + 1];
            for (k = start; k < end && f < freq_[k]; k++) {}
            while (j >= k) {
                freq_[i] = freq_[j];
                child_[i] = child_[j];
                i--;
                j--;
            }
            freq_[i] = (uint16_t)f;
            child_[i] = (int16_t)(l + 1);
            i--;
            l -= 2;
        }
        f = 0;
        for (i = start; i < end; i++) {
            if ((j = child_[i]) < 0) {
                if (~j >= TREESIZE / 2) { bad_ = true; return; }
                snode_[~j] = (int16_t)i;
            } else {
                if (!InTree(j)) { bad_ = true; return; }
                parent_[j] = parent_[j - 1] = (int16_t)i;
            }
            if ((g = freq_[i]) == f) {
                block_[i] = (int16_t)b;
            } else {
                edge_[b = block_[i] = NewBlock()] = (int16_t)i;
                f = g;
            }
        }
    }
    // Raises the frequency of node p (after moving it to the front of its block); returns the parent.
    int SwapInc(int p) {
        if (!InTree(p) || block_[p] < 0 || block_[p] >= TREESIZE || !InTree(edge_[block_[p]])) { bad_ = true; return ROOT_C; }
        int b = block_[p], q = edge_[b];
        bool adjust = false;
        if (q != p) {  // swap with the leader of the block
            int r = child_[p], s = child_[q];
            if (r == 0 || s == 0 || r >= TREESIZE || s >= TREESIZE) { bad_ = true; return ROOT_C; }
            child_[p] = (int16_t)s;
            child_[q] = (int16_t)r;
            if ((r < 0 && ~r >= TREESIZE / 2) || (s < 0 && ~s >= TREESIZE / 2)) { bad_ = true; return ROOT_C; }
            if (r >= 0) parent_[r] = parent_[r - 1] = (int16_t)q;
            else snode_[~r] = (int16_t)q;
            if (s >= 0) parent_[s] = parent_[s - 1] = (int16_t)p;
            else snode_[~s] = (int16_t)p;
            p = q;
            adjust = true;
        } else if (p + 1 < TREESIZE && b == block_[p + 1]) {
            adjust = true;
        }
        if (adjust) {
            if (edge_[b] + 1 >= TREESIZE) { bad_ = true; return ROOT_C; }
            edge_[b]++;
            if (++freq_[p] == freq_[p - 1]) block_[p] = block_[p - 1];
            else edge_[block_[p] = NewBlock()] = (int16_t)p;  // new block
        } else if (++freq_[p] == freq_[p - 1]) {
            FreeBlock((int16_t)b);  // the block disappears
            block_[p] = block_[p - 1];
        }
        return parent_[p];
    }
    void UpdateC(int c) {
        if (freq_[ROOT_C] == 0x8000) Reconst(0, nmax_ * 2 - 1);
        freq_[ROOT_C]++;
        int q = snode_[c];
        do {
            q = SwapInc(q);
        } while (q != ROOT_C && !bad_);
    }
    void UpdateP(int p) {
        if (totalP_ == 0x8000) {
            Reconst(ROOT_P, mostP_ + 1);
            totalP_ = freq_[ROOT_P];
            freq_[ROOT_P] = 0xFFFF;
        }
        int q = snode_[p + N_CHAR];
        while (q != ROOT_P && !bad_) q = SwapInc(q);
        totalP_++;
    }
    // -lh2-: the position tree grows by one symbol each 64 bytes of output.
    void MakeNewNode(int p) {
        int r = mostP_ + 1, q = r + 1;
        if (q >= TREESIZE || child_[mostP_] >= 0 || ~child_[mostP_] >= TREESIZE / 2) { bad_ = true; return; }
        snode_[~(child_[r] = child_[mostP_])] = (int16_t)r;
        child_[q] = (int16_t)~(p + N_CHAR);
        child_[mostP_] = (int16_t)q;
        freq_[r] = freq_[mostP_];
        freq_[q] = 0;
        block_[r] = block_[mostP_];
        if (mostP_ == ROOT_P) {
            freq_[ROOT_P] = 0xFFFF;
            edge_[block_[ROOT_P]]++;
        }
        parent_[r] = parent_[q] = (int16_t)mostP_;
        edge_[block_[q] = NewBlock()] = snode_[p + N_CHAR] = (int16_t)q;
        mostP_ = q;
        UpdateP(p);
    }
    int WalkTree(int c) {  // from child_[root] down to a leaf; returns ~leaf
        int guard = 0;
        while (c > 0) {
            if (c >= TREESIZE) { bad_ = true; return 0; }
            c = child_[c - GetBit()];
            if (++guard > TREESIZE) { bad_ = true; return 0; }
        }
        return ~c;
    }
    int DecodeCDyn() {
        int c = child_[ROOT_C];
        if (c < 1 || c >= TREESIZE) { bad_ = true; return 0; }
        c = child_[c - GetBit()];  // the code tree has at least two leaves
        c = WalkTree(c);
        if (bad_ || c < 0 || c >= nmax_) { bad_ = true; return 0; }
        UpdateC(c);
        if (c == n1_) c += (int)GetBits(8);
        return c;
    }
    unsigned DecodePDyn(uint64_t count) {
        while (count > nextcount_) {
            MakeNewNode((int)(nextcount_ / 64));
            if (bad_) return 0;
            if ((nextcount_ += 64) >= nn_) nextcount_ = UINT64_MAX;
        }
        int c = WalkTree(child_[ROOT_P]) - N_CHAR;
        if (bad_ || c < 0 || c >= 128) { bad_ = true; return 0; }
        UpdateP(c);
        return ((unsigned)c << 6) + GetBits(6);
    }

    Method m_;
    int np_ = 0;
    unsigned blocksize_ = 0;
    unsigned matchpos_ = 0;
    int flag_ = 0, flagcnt_ = 0;
    uint8_t cLen_[N1] = {0}, ptLen_[128] = {0};
    uint16_t cTable_[4096] = {0}, ptTable_[256] = {0};
    // adaptive trees
    int16_t child_[TREESIZE] = {0}, parent_[TREESIZE] = {0}, block_[TREESIZE] = {0}, edge_[TREESIZE] = {0},
            stock_[TREESIZE] = {0}, snode_[TREESIZE / 2] = {0};
    uint16_t freq_[TREESIZE] = {0};
    uint16_t totalP_ = 0;
    int avail_ = 0, n1_ = 0, nmax_ = 0, mostP_ = 0;
    uint64_t nextcount_ = 0, nn_ = 0;
};

// ---------------------------------------------------------------------------
// Archive structure
// ---------------------------------------------------------------------------
struct LzhEntry {
    std::wstring name;
    uint64_t dataOfs = 0, packed = 0, size = 0;
    uint32_t time = 0;  // Unix time
    char method[6] = {0};
    uint16_t crc = 0;
    bool lhark = false;  // -lh7- written by LHARK (level 1 header with OS type ' ')
};

struct LzhArc {
    std::wstring path;
    uint64_t fsize = 0, mtime = 0;
    std::vector<LzhEntry> entries;
};

bool ReadAt(HANDLE f, uint64_t ofs, void* buf, size_t n) {
    size_t total = 0;
    while (total < n) {
        OVERLAPPED ov = {};
        uint64_t o = ofs + total;
        ov.Offset = (DWORD)o;
        ov.OffsetHigh = (DWORD)(o >> 32);
        DWORD got = 0;
        if (!ReadFile(f, (char*)buf + total, (DWORD)std::min<size_t>(n - total, 64u << 20), &got, &ov) || !got)
            return false;
        total += got;
    }
    return true;
}

uint16_t U16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
uint32_t U32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

uint32_t DosToUnix(uint32_t dos) {
    FILETIME lft, uft;
    if (!DosDateTimeToFileTime((WORD)(dos >> 16), (WORD)(dos & 0xFFFF), &lft) || !LocalFileTimeToFileTime(&lft, &uft))
        return 0;
    uint64_t ft = ((uint64_t)uft.dwHighDateTime << 32) | uft.dwLowDateTime;
    const uint64_t epoch = 116444736000000000ull;
    return ft > epoch ? (uint32_t)((ft - epoch) / 10000000ull) : 0;
}

// Names are usually Shift_JIS (OEM code page); 0xFF is the LHA path separator.
std::wstring LzhName(std::string raw) {
    for (auto& c : raw)
        if ((unsigned char)c == 0xFF || c == '/') c = '\\';
    if (raw.empty()) return std::wstring();
    UINT cp = GetOEMCP();
    bool ascii = true;
    for (unsigned char c : raw)
        if (c >= 0x80) { ascii = false; break; }
    if (!ascii && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, raw.data(), (int)raw.size(), nullptr, 0) > 0)
        cp = CP_UTF8;
    int n = MultiByteToWideChar(cp, 0, raw.data(), (int)raw.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(cp, 0, raw.data(), (int)raw.size(), &w[0], n);
    while (!w.empty() && w[0] == L'\\') w.erase(w.begin());
    return w;
}

// Extended headers (levels 1 / 2: 2-byte sizes, level 3: 4-byte sizes). Returns false on a malformed chain.
bool ReadExtHeaders(HANDLE f, uint64_t& ofs, uint32_t nextSize, std::string& fname, std::string& dir,
                    uint32_t& unixTime, uint64_t* extTotal, uint64_t limit, int sizeBytes = 2) {
    int guard = 0;
    while (nextSize != 0) {
        if (nextSize < (uint32_t)(1 + sizeBytes) || ofs + nextSize > limit || nextSize > (1u << 20) || ++guard > 4096)
            return false;
        std::vector<uint8_t> h(nextSize);
        if (!ReadAt(f, ofs, h.data(), nextSize)) return false;
        ofs += nextSize;
        if (extTotal) *extTotal += nextSize;
        uint8_t type = h[0];
        size_t dl = nextSize - 1 - sizeBytes;
        const char* d = (const char*)&h[1];
        if (type == 0x01) fname.assign(d, dl);
        else if (type == 0x02) dir.assign(d, dl);
        else if (type == 0x54 && dl >= 4) unixTime = U32((const uint8_t*)d);
        else if (type == 0x41 && dl >= 16) {  // Windows FILETIMEs: create, modify, access
            uint64_t ft = (uint64_t)U32((const uint8_t*)d + 8) | ((uint64_t)U32((const uint8_t*)d + 12) << 32);
            const uint64_t epoch = 116444736000000000ull;
            if (ft > epoch) unixTime = (uint32_t)((ft - epoch) / 10000000ull);
        }
        nextSize = sizeBytes == 4 ? U32(&h[nextSize - 4]) : U16(&h[nextSize - 2]);
    }
    return true;
}

bool ParseLzh(const std::wstring& path, LzhArc& arc, std::wstring* err) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        if (err) *err = T("err.cant_open");
        return false;
    }
    LARGE_INTEGER sz;
    GetFileSizeEx(f, &sz);
    const uint64_t fsize = (uint64_t)sz.QuadPart;
    uint64_t ofs = 0;
    bool ok = true, any = false;
    while (ofs + 22 <= fsize) {
        uint8_t b[24] = {0};
        if (!ReadAt(f, ofs, b, std::min<uint64_t>(24, fsize - ofs))) { ok = false; break; }
        if (b[0] == 0) break;  // end of archive
        if (b[2] != '-' || b[3] != 'l' || b[6] != '-') {
            if (!any) { ok = false; break; }  // not an LHA archive
            break;
        }
        LzhEntry e;
        memcpy(e.method, b + 2, 5);
        uint8_t level = b[20];
        e.packed = U32(b + 7);
        e.size = U32(b + 11);
        std::string fname, dir;
        uint32_t unixTime = 0;
        if (level == 0 || level == 1) {
            uint32_t hsize = b[0];
            std::vector<uint8_t> h(hsize + 2);
            // (the fixed part, up to the name length at 21, and the CRC after the name must fit in it)
            if (hsize + 2 < 24 || ofs + hsize + 2 > fsize || !ReadAt(f, ofs, h.data(), h.size())) { ok = false; break; }
            uint8_t nlen = h[21];
            if (22u + nlen + 2 > h.size()) { ok = false; break; }
            fname.assign((const char*)&h[22], nlen);
            e.crc = U16(&h[22 + nlen]);
            if (level == 1 && 22u + nlen + 3 <= h.size() && h[22 + nlen + 2] == ' ' && !strcmp(e.method, "-lh7-"))
                e.lhark = true;
            e.time = DosToUnix(U32(&h[15]));
            uint64_t next = ofs + hsize + 2;
            if (level == 1) {
                uint16_t nextSize = U16(&h[hsize]);  // last 2 bytes of the base header
                uint64_t extTotal = 0;
                if (!ReadExtHeaders(f, next, nextSize, fname, dir, unixTime, &extTotal, fsize)) { ok = false; break; }
                if (extTotal > e.packed) { ok = false; break; }
                e.packed -= extTotal;  // level 1: the compressed size includes the extended headers
            }
            e.dataOfs = next;
        } else if (level == 2) {
            uint16_t total = U16(b);
            uint8_t h26[26];
            if (ofs + 26 > fsize || !ReadAt(f, ofs, h26, 26)) { ok = false; break; }
            e.crc = U16(h26 + 21);
            unixTime = U32(h26 + 15);
            uint64_t p = ofs + 26;
            if (!ReadExtHeaders(f, p, U16(h26 + 24), fname, dir, unixTime, nullptr, fsize)) { ok = false; break; }
            if (h26[23] == 'K') total += 2;  // LHa for OS-9/68k: the length is 2 bytes short
            e.dataOfs = ofs + total;
            if (total < 26) { ok = false; break; }
        } else if (level == 3) {
            uint8_t h32[32];
            if (ofs + 32 > fsize || !ReadAt(f, ofs, h32, 32)) { ok = false; break; }
            if (U16(h32) != 4) { ok = false; break; }  // word size of the level 3 header
            e.crc = U16(h32 + 21);
            unixTime = U32(h32 + 15);
            uint32_t total = U32(h32 + 24);
            uint64_t p = ofs + 32;
            if (!ReadExtHeaders(f, p, U32(h32 + 28), fname, dir, unixTime, nullptr, fsize, 4)) { ok = false; break; }
            if (total < 32) { ok = false; break; }
            e.dataOfs = ofs + total;
        } else {
            if (err) *err = T("err.lzh_header");
            ok = false;
            break;
        }
        if (unixTime) e.time = unixTime;
        if (e.dataOfs + e.packed > fsize) { ok = false; break; }
        any = true;
        std::string full = dir;
        if (!full.empty() && (unsigned char)full.back() != 0xFF && full.back() != '/' && full.back() != '\\') full += '\\';
        full += fname;
        e.name = LzhName(full);
        const uint64_t nextOfs = e.dataOfs + e.packed;
        if (strcmp(e.method, "-lhd-") != 0 && !e.name.empty()) arc.entries.push_back(std::move(e));  // skip directories
        if (arc.entries.size() >= kMaxEntries) break;  // (a file of millions of tiny headers: the rest is not listed)
        ofs = nextOfs;
    }
    CloseHandle(f);
    if (!ok && !any) {
        if (err && err->empty()) *err = T("err.lzh_bad");
        return false;
    }
    return true;
}

std::mutex g_mutex;
std::list<std::shared_ptr<LzhArc>> g_arcs;  // MRU

std::shared_ptr<LzhArc> OpenLzh(const std::wstring& path, std::wstring* err) {
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)) {
        if (err) *err = T("err.cant_open");
        return nullptr;
    }
    uint64_t fsize = ((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
    uint64_t mtime = ((uint64_t)fa.ftLastWriteTime.dwHighDateTime << 32) | fa.ftLastWriteTime.dwLowDateTime;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        for (auto it = g_arcs.begin(); it != g_arcs.end(); ++it) {
            if (_wcsicmp((*it)->path.c_str(), path.c_str()) == 0) {
                auto a = *it;
                g_arcs.erase(it);
                if (a->fsize == fsize && a->mtime == mtime) {
                    g_arcs.push_front(a);
                    return a;
                }
                break;
            }
        }
    }
    auto a = std::make_shared<LzhArc>();
    a->path = path;
    a->fsize = fsize;
    a->mtime = mtime;
    if (!ParseLzh(path, *a, err)) return nullptr;
    std::lock_guard<std::mutex> lk(g_mutex);
    g_arcs.push_front(a);
    while (g_arcs.size() > 8) g_arcs.pop_back();
    return a;
}

// Methods: dictionary bits for -lh4- .. -lh7- / -lhx- (LhDecoder), else OldLhDecoder or stored.
int DicBits(const char* m) {
    if (!strcmp(m, "-lh4-")) return 12;
    if (!strcmp(m, "-lh5-")) return 13;
    if (!strcmp(m, "-lh6-")) return 15;
    if (!strcmp(m, "-lh7-")) return 16;
    if (!strcmp(m, "-lhx-")) return 20;  // dictionary up to 2^19, distance codes for 20 bits
    return 0;
}
bool IsStored(const char* m) { return !strcmp(m, "-lh0-") || !strcmp(m, "-lz4-"); }
int OldMethod(const char* m) {  // OldLhDecoder::Method, or -1
    if (!strcmp(m, "-lh1-")) return OldLhDecoder::LH1;
    if (!strcmp(m, "-lh2-")) return OldLhDecoder::LH2;
    if (!strcmp(m, "-lh3-")) return OldLhDecoder::LH3;
    if (!strcmp(m, "-lzs-")) return OldLhDecoder::LZS;
    if (!strcmp(m, "-lz5-")) return OldLhDecoder::LZ5;
    return -1;
}
bool MethodSupported(const char* m) { return IsStored(m) || DicBits(m) || OldMethod(m) >= 0; }

}  // namespace

bool LzhSupportedOnly(const std::wstring& path) {
    auto a = OpenLzh(path, nullptr);
    if (!a) return false;
    for (const auto& e : a->entries)
        if (!MethodSupported(e.method)) return false;
    return true;
}

bool LzhList(const std::wstring& path, std::vector<ArcEntry>& out, std::wstring* err) {
    auto a = OpenLzh(path, err);
    if (!a) return false;
    for (size_t i = 0; i < a->entries.size(); i++) {
        const LzhEntry& e = a->entries[i];
        ArcEntry ae;
        ae.pos = (uint32_t)i;
        ae.size = (uint32_t)std::min<uint64_t>(e.size, 0xFFFFFFFFu);
        ae.time = e.time;
        ae.name = e.name;
        out.push_back(std::move(ae));
    }
    return true;
}

bool LzhGet(const std::wstring& path, uint32_t index, std::vector<uint8_t>& out, std::wstring* err) {
    auto a = OpenLzh(path, err);
    if (!a) return false;
    if (index >= a->entries.size()) {
        if (err) *err = T("err.arc_no_entry");
        return false;
    }
    const LzhEntry& e = a->entries[index];
    if (e.size > kMaxEntry || e.packed > kMaxEntry) {
        if (err) *err = T("err.too_large");
        return false;
    }
    int dicbit = DicBits(e.method);
    const int old = OldMethod(e.method);
    bool stored = IsStored(e.method);
    // (no ratio limit for the compressed methods: a block with a single code takes no bits per code, so
    // 24 KB of -lh5- may hold 400 MB of zeros; the size is only limited by kMaxEntry)
    if (stored && e.size != e.packed) {
        if (err) *err = T("err.lzh_extract");
        return false;
    }
    if (!stored && !dicbit && old < 0) {
        if (err) *err = TF("err.lzh_method", {std::wstring(e.method, e.method + 5)});
        return false;
    }
    std::vector<uint8_t> packed;
    try {
        packed.resize((size_t)e.packed);
        out.resize((size_t)e.size);
    } catch (...) {
        if (err) *err = T("err.no_memory");
        return false;
    }
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        if (err) *err = T("err.cant_open");
        return false;
    }
    bool rd = packed.empty() || ReadAt(f, e.dataOfs, packed.data(), packed.size());
    CloseHandle(f);
    if (!rd) {
        if (err) *err = T("err.cant_read");
        return false;
    }
    bool ok;
    if (stored) {
        ok = packed.size() == out.size();
        if (ok && !out.empty()) memcpy(out.data(), packed.data(), out.size());
    } else if (old >= 0) {
        std::unique_ptr<OldLhDecoder> dec(new OldLhDecoder(packed.data(), packed.size(), (OldLhDecoder::Method)old));
        ok = dec->Decode(out.data(), out.size());
    } else {
        std::unique_ptr<LhDecoder> dec(new LhDecoder(packed.data(), packed.size(), dicbit, e.lhark));
        ok = dec->Decode(out.data(), out.size());
    }
    if (ok && Crc16(out.data(), out.size()) != e.crc) ok = false;
    if (!ok) {
        out.clear();
        if (err) *err = T("err.lzh_extract");
        return false;
    }
    return true;
}
