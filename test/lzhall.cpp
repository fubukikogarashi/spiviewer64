// Decodes every entry of every LZH / LZS file below a folder with the built-in reader (CRC-checked).
#include "../viewer/app.h"
#include <cstdio>
static void Out(const std::wstring& w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    fwrite(s.data(), 1, s.size(), stdout);
    fputc('\n', stdout);
}
bool LzhList(const std::wstring& path, std::vector<ArcEntry>& out, std::wstring* err);
bool LzhGet(const std::wstring& path, uint32_t index, std::vector<uint8_t>& out, std::wstring* err);
static int files = 0, entries = 0, bad = 0;
static void Walk(const std::wstring& dir) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        std::wstring n = fd.cFileName;
        if (n == L"." || n == L"..") continue;
        std::wstring p = dir + L"\\" + n;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { Walk(p); continue; }
        size_t d = n.rfind(L'.');
        std::wstring ext = d == std::wstring::npos ? L"" : n.substr(d + 1);
        for (auto& c : ext) c = towlower(c);
        if (ext != L"lzh" && ext != L"lha" && ext != L"lzs") continue;
        std::vector<ArcEntry> list;
        std::wstring err;
        files++;
        if (!LzhList(p, list, &err)) { Out(L"LIST FAIL " + p + L" : " + err); bad++; continue; }
        for (auto& e : list) {
            std::vector<uint8_t> out;
            entries++;
            if (!LzhGet(p, e.pos, out, &err)) { Out(L"FAIL " + p + L" : " + e.name + L" : " + err); bad++; }
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}
int wmain(int argc, wchar_t** argv) {
    Walk(argv[1]);
    printf("files %d entries %d failures %d\n", files, entries, bad);
    return bad ? 1 : 0;
}
