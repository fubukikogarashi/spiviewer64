// Localization: every text spiviewer64 shows comes from a localization file (KEY=text, UTF-8 with BOM),
// named in the INI ([Language] Dir and File, default lang\ja_jp.txt in the spiviewer64.exe folder). The Japanese file is also
// built into the program (lang/ja_jp.txt -> lang_embedded.inc): it is used when the file is missing, and
// for keys a file does not have (a translation that is not complete yet).
//   ; comment            lines starting with ; or # are comments
//   KEY=text             the text is taken as it is after '=' (spaces included)
//   \n = line break, \t = tab, \\ = backslash; {1} {2} ... = values filled in by spiviewer64
// Counted words ("3 files") have one key per plural category of the language: KEY.zero / KEY.one /
// KEY.two / KEY.few / KEY.many / KEY.other (CLDR categories for whole numbers), chosen by plural.rule
// (see PluralCategory). A missing category falls back to KEY.other, then KEY (no plural forms: KEY only).
// Numbers are grouped with fmt.thousands (e.g. "," "." or a no-break space), from fmt.group_min + 3
// digits on (2: Spanish and Polish write 1234 but 12 345).
#include "app.h"
#include <map>

#include "lang_embedded.inc"

namespace {

std::map<std::string, std::wstring> g_text;  // read once at start-up (read-only afterwards)
bool g_loaded = false;
std::wstring g_file;  // the file in use ("" = the built-in Japanese)

void Parse(const char* p, size_t n, std::map<std::string, std::wstring>& out) {
    if (n >= 3 && (uint8_t)p[0] == 0xEF && (uint8_t)p[1] == 0xBB && (uint8_t)p[2] == 0xBF) { p += 3; n -= 3; }
    size_t i = 0;
    while (i < n) {
        size_t e = i;
        while (e < n && p[e] != '\n') e++;
        size_t le = e;
        if (le > i && p[le - 1] == '\r') le--;
        std::string line(p + i, le - i);
        i = e + 1;
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) key.pop_back();
        size_t b = 0;
        while (b < key.size() && (key[b] == ' ' || key[b] == '\t')) b++;
        key = key.substr(b);
        if (key.empty()) continue;
        const std::string raw = line.substr(eq + 1);
        std::string v;
        for (size_t k = 0; k < raw.size(); k++) {
            if (raw[k] == '\\' && k + 1 < raw.size()) {
                const char c = raw[++k];
                if (c == 'n') v += "\r\n";
                else if (c == 't') v += '\t';
                else if (c == '\\') v += '\\';
                else { v += '\\'; v += c; }
            } else {
                v += raw[k];
            }
        }
        out[key] = U8ToW(v);
    }
}

void EnsureLoaded() {
    if (g_loaded) return;
    g_loaded = true;
    Parse((const char*)kEmbeddedLang, sizeof kEmbeddedLang, g_text);
}

}  // namespace

bool LangInit(const std::wstring& file) {
    g_loaded = false;
    g_text.clear();
    EnsureLoaded();  // the built-in Japanese first: a file without some keys still shows them
    g_file.clear();
    if (file.empty()) return false;
    HANDLE f = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;  // missing: the built-in Japanese
    LARGE_INTEGER sz;
    std::string data;
    bool ok = GetFileSizeEx(f, &sz) && sz.QuadPart > 0 && sz.QuadPart < (16 << 20);
    if (ok) {
        data.resize((size_t)sz.QuadPart);
        DWORD got = 0;
        ok = ReadFile(f, &data[0], (DWORD)data.size(), &got, nullptr) && got == data.size();
    }
    CloseHandle(f);
    if (!ok) return false;
    if (data.size() >= 2 && (uint8_t)data[0] == 0xFF && (uint8_t)data[1] == 0xFE) {  // saved as UTF-16 by mistake
        data = WToU8(std::wstring((const wchar_t*)(data.data() + 2), (data.size() - 2) / sizeof(wchar_t)));
    }
    Parse(data.data(), data.size(), g_text);
    g_file = file;
    return true;
}

const std::wstring& LangFile() { return g_file; }

const std::wstring& T(const char* key) {
    EnsureLoaded();
    auto it = g_text.find(key);
    if (it != g_text.end()) return it->second;
    static std::mutex mm;
    static std::map<std::string, std::wstring> missing;  // (a key the program uses but no file has: shown as [key])
    std::lock_guard<std::mutex> lk(mm);
    std::wstring& m = missing[key];
    if (m.empty()) m = L"[" + U8ToW(key) + L"]";
    return m;
}

std::wstring TF(const char* key, std::initializer_list<std::wstring> args) {
    const std::wstring& f = T(key);
    std::wstring r;
    r.reserve(f.size() + 32);
    for (size_t i = 0; i < f.size(); i++) {
        if (f[i] == L'{' && i + 2 < f.size() && f[i + 1] >= L'1' && f[i + 1] <= L'9' && f[i + 2] == L'}') {
            const size_t n = (size_t)(f[i + 1] - L'1');
            if (n < args.size()) r += *(args.begin() + n);
            i += 2;
        } else {
            r += f[i];
        }
    }
    return r;
}

bool LangHasKey(const char* key) {
    EnsureLoaded();
    return g_text.count(key) != 0;
}

// CLDR plural categories of whole numbers. plural.rule names the language (for pt: pt_pt or pt_br).
const char* PluralCategory(uint64_t n) {
    const std::wstring& r = T("plural.rule");
    const bool million = n != 0 && n % 1000000 == 0;  // "1 millón de ...", "1 million de ..."
    auto is = [&](std::initializer_list<const wchar_t*> names) {
        for (const wchar_t* x : names)
            if (r == x) return true;
        return false;
    };
    if (is({L"en", L"de", L"sv", L"nb", L"da", L"fi", L"el", L"tr", L"hu"})) return n == 1 ? "one" : "other";
    if (is({L"es", L"it", L"pt_pt"})) return n == 1 ? "one" : million ? "many" : "other";
    if (is({L"fr", L"pt_br"})) return n <= 1 ? "one" : million ? "many" : "other";  // 0 and 1 are singular
    const uint64_t d1 = n % 10, d2 = n % 100;
    if (r == L"pl") {  // 1 / 2-4, 22-24 ... (not 12-14) / 0, 5-21, 25 ...
        if (n == 1) return "one";
        return (d1 >= 2 && d1 <= 4 && !(d2 >= 12 && d2 <= 14)) ? "few" : "many";
    }
    if (r == L"cs") return n == 1 ? "one" : (n >= 2 && n <= 4) ? "few" : "other";  // 1 / 2-4 / 0, 5 ...
    if (r == L"is") return (d1 == 1 && d2 != 11) ? "one" : "other";                // 1, 21, 31 ... (not 11)
    if (r == L"ga") {                                                                // 1 / 2 / 3-6 / 7-10 / 0, 11 ...
        if (n == 1) return "one";
        if (n == 2) return "two";
        if (n >= 3 && n <= 6) return "few";
        return (n >= 7 && n <= 10) ? "many" : "other";
    }
    if (r == L"cy") {  // 0 / 1 / 2 / 3 / 6 / the rest
        switch (n) {
            case 0: return "zero";
            case 1: return "one";
            case 2: return "two";
            case 3: return "few";
            case 6: return "many";
            default: return "other";
        }
    }
    return "other";  // ja / ko / zh / yue / wuu (no plural forms) and an unknown rule
}

std::wstring FormatFileTime(uint64_t ft) {
    if (!ft) return T("cat.unknown_time");
    FILETIME u, l;
    u.dwLowDateTime = (DWORD)ft;
    u.dwHighDateTime = (DWORD)(ft >> 32);
    SYSTEMTIME st;
    if (!FileTimeToLocalFileTime(&u, &l) || !FileTimeToSystemTime(&l, &st)) return T("cat.unknown_time");
    auto two = [](unsigned v) {
        wchar_t b[8];
        swprintf(b, 8, L"%02u", v);
        return std::wstring(b);
    };
    auto num = [](unsigned v) { return std::to_wstring(v); };
    const unsigned h12 = st.wHour % 12 == 0 ? 12 : st.wHour % 12;
    const std::wstring date = TF("fmt.date", {num(st.wYear), two(st.wMonth), two(st.wDay), num(st.wMonth), num(st.wDay)});
    const std::wstring time = TF("fmt.time", {two(st.wHour), two(st.wMinute), two(st.wSecond), num(h12),
                                              T(st.wHour < 12 ? "fmt.am" : "fmt.pm"), num(st.wHour)});
    return TF("fmt.datetime", {date, time});
}

std::wstring FormatNumber(uint64_t n) {
    std::wstring d = std::to_wstring(n);
    const std::wstring& sep = T("fmt.thousands");
    int minGroup = (int)wcstol(T("fmt.group_min").c_str(), nullptr, 10);
    if (minGroup < 1 || minGroup > 3) minGroup = 1;
    if (!LangHasKey("fmt.thousands") || sep.empty() || d.size() < (size_t)(3 + minGroup)) return d;
    for (int i = (int)d.size() - 3; i > 0; i -= 3) d.insert((size_t)i, sep);
    return d;
}

std::wstring TN(const char* key, uint64_t n) {
    std::string k = std::string(key) + "." + PluralCategory(n);
    if (!LangHasKey(k.c_str())) {
        k = std::string(key) + ".other";
        if (!LangHasKey(k.c_str())) k = key;
    }
    return TF(k.c_str(), {FormatNumber(n)});
}
