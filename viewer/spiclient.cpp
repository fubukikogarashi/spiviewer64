#include "app.h"
#include "../common/protocol.h"
#include <psapi.h>

using namespace proto;

SpiClient g_spi;

// A message from spihost32.exe is a key of the localization file ("host.*"); anything else is shown as it is.
static std::wstring HostMessage(const std::string& m) {
    if (m.compare(0, 5, "host.") == 0 && LangHasKey(m.c_str())) return T(m.c_str());
    return U8ToW(m);
}

// The host is killed by the job object (KILL_ON_JOB_CLOSE) when this process exits,
// so no locking is needed at shutdown (a worker may still be blocked inside a plug-in).
SpiClient::~SpiClient() {}

void SpiClient::Stop() {
    std::lock_guard<std::mutex> lk(io_);
    KillLocked();
}

uint64_t SpiClient::HostMemoryBytes() {
    DWORD pid = hostPid_.load();
    if (!pid) return 0;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return 0;
    PROCESS_MEMORY_COUNTERS pmc = {sizeof pmc};
    uint64_t r = 0;
    DWORD code = 0;
    if (GetExitCodeProcess(h, &code) && code == STILL_ACTIVE && GetProcessMemoryInfo(h, &pmc, sizeof pmc)) r = pmc.WorkingSetSize;
    CloseHandle(h);
    return r;
}

void SpiClient::KillLocked() {
    hostPid_ = 0;
    if (wr_) { CloseHandle(wr_); wr_ = nullptr; }
    if (rd_) { CloseHandle(rd_); rd_ = nullptr; }
    if (proc_) {
        if (WaitForSingleObject(proc_, 0) == WAIT_TIMEOUT) {
            TerminateProcess(proc_, 1);
            WaitForSingleObject(proc_, 3000);
        }
        CloseHandle(proc_);
        proc_ = nullptr;
    }
}

void SpiClient::CrashLocked(std::wstring* err) {
    KillLocked();
    if (err) *err = T("err.host_crash");
}

bool SpiClient::LaunchLocked(std::wstring* err) {
    std::wstring exe = JoinPath(ExeDir(), L"spihost32.exe");
    if (!FileExists(exe)) {
        if (err) *err = T("err.host_missing");
        return false;
    }
    SECURITY_ATTRIBUTES sa = {sizeof sa, nullptr, TRUE};
    HANDLE inR = nullptr, inW = nullptr, outR = nullptr, outW = nullptr;
    if (!CreatePipe(&inR, &inW, &sa, 1 << 20)) { if (err) *err = T("err.pipe"); return false; }
    if (!CreatePipe(&outR, &outW, &sa, 1 << 20)) {
        CloseHandle(inR); CloseHandle(inW);
        if (err) *err = T("err.pipe");
        return false;
    }
    SetHandleInformation(inW, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(outR, HANDLE_FLAG_INHERIT, 0);

    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    std::vector<char> attrBuf(attrSize);
    auto attrs = (LPPROC_THREAD_ATTRIBUTE_LIST)attrBuf.data();
    bool attrOk = InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize) != FALSE;
    HANDLE inherit[2] = {inR, outW};
    if (attrOk)
        attrOk = UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof inherit,
                                           nullptr, nullptr) != FALSE;

    STARTUPINFOEXW si = {};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = inR;
    si.StartupInfo.hStdOutput = outW;
    si.StartupInfo.hStdError = nullptr;
    si.lpAttributeList = attrOk ? attrs : nullptr;
    PROCESS_INFORMATION pi = {};
    std::wstring cmd = L"\"" + exe + L"\"";
    const wchar_t* cwd = (!dir_.empty() && IsDirectory(dir_)) ? dir_.c_str() : nullptr;
    BOOL ok = CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW | (attrOk ? EXTENDED_STARTUPINFO_PRESENT : 0), nullptr, cwd,
                             &si.StartupInfo, &pi);
    if (attrOk) DeleteProcThreadAttributeList(attrs);
    CloseHandle(inR);
    CloseHandle(outW);
    if (!ok) {
        CloseHandle(inW);
        CloseHandle(outR);
        if (err) *err = T("err.host_start");
        return false;
    }
    CloseHandle(pi.hThread);
    if (!job_) {
        job_ = CreateJobObjectW(nullptr, nullptr);
        if (job_) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {};
            li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &li, sizeof li);
        }
    }
    if (job_) AssignProcessToJobObject(job_, pi.hProcess);
    proc_ = pi.hProcess;
    hostPid_ = pi.dwProcessId;
    wr_ = inW;
    rd_ = outR;
    return true;
}

bool SpiClient::SendLocked(uint32_t cmd, const void* p, size_t n, const void* extra, size_t extraLen) {
    Header h{cmd, 0, (uint64_t)n + extraLen};
    if (!WriteAll(wr_, &h, sizeof h)) return false;
    if (n && !WriteAll(wr_, p, n)) return false;
    if (extraLen && !WriteAll(wr_, extra, extraLen)) return false;
    return true;
}

bool SpiClient::RecvSmallLocked(uint32_t& status, std::vector<uint8_t>& out) {
    Header h;
    if (!ReadAll(rd_, &h, sizeof h)) return false;
    if (h.len > kMaxPayload) return false;
    status = h.code;
    try {
        out.resize((size_t)h.len);
    } catch (...) {
        return false;
    }
    return h.len == 0 || ReadAll(rd_, out.data(), h.len);
}

bool SpiClient::EnsureLocked(std::wstring* err) {
    if (proc_ && WaitForSingleObject(proc_, 0) == WAIT_TIMEOUT) return true;
    KillLocked();
    // Failures here say nothing about the file being read: callers must not mark it as broken.
    MarkTemporaryFailure();
    if (dir_.empty()) {
        if (err) *err = T("err.plugin_dir_unset");
        return false;
    }
    if (!LaunchLocked(err)) return false;

    Writer w;
    w.str(WToU8(dir_));
    uint32_t st = 0;
    std::vector<uint8_t> resp;
    if (!SendLocked(CMD_LOAD_PLUGINS, w.b.data(), w.b.size()) || !RecvSmallLocked(st, resp) || st != ST_OK) {
        KillLocked();
        if (err) *err = T("err.host_crash_load");
        return false;
    }
    Reader r(resp.data(), resp.size());
    std::vector<SpiPluginInfo> list;
    uint32_t n = r.u32();
    for (uint32_t i = 0; i < n && r.ok; i++) {
        SpiPluginInfo p;
        p.type = r.u32();
        p.file = U8ToW(r.str());
        p.desc = U8ToW(r.str());
        uint32_t nf = r.u32();
        for (uint32_t k = 0; k < nf && r.ok; k++) {
            std::wstring pat = U8ToW(r.str());
            r.str();  // description
            // "*.jpg;*.jpeg" -> jpg, jpeg
            size_t s = 0;
            while (s <= pat.size()) {
                size_t e = pat.find(L';', s);
                if (e == std::wstring::npos) e = pat.size();
                std::wstring t = pat.substr(s, e - s);
                while (!t.empty() && (t.front() == L' ' || t.front() == L'*')) t.erase(t.begin());
                while (!t.empty() && t.back() == L' ') t.pop_back();
                if (!t.empty() && t.front() == L'.') t.erase(t.begin());
                if (!t.empty() && t.find_first_of(L"*?.") == std::wstring::npos) p.exts.push_back(ToLower(t));
                s = e + 1;
            }
        }
        list.push_back(std::move(p));
    }
    ClearTemporaryFailureFlag();
    std::lock_guard<std::mutex> lk(sets_);
    plugins_ = list;
    imgExt_.clear();
    arcExt_.clear();
    hasImage_ = false;
    for (const auto& p : plugins_) {
        if (p.type == PT_IMAGE) hasImage_ = true;
        for (const auto& e : p.exts) (p.type == PT_ARCHIVE ? arcExt_ : imgExt_).insert(e);
    }
    return true;
}

bool SpiClient::Start(const std::wstring& pluginDir, std::wstring* err) {
    std::lock_guard<std::mutex> lk(io_);
    KillLocked();
    dir_ = StripSlash(pluginDir);
    {
        std::lock_guard<std::mutex> lk2(sets_);
        plugins_.clear();
        imgExt_.clear();
        arcExt_.clear();
        hasImage_ = false;
    }
    if (dir_.empty()) return true;
    return EnsureLocked(err);
}

std::vector<SpiPluginInfo> SpiClient::Plugins() {
    std::lock_guard<std::mutex> lk(sets_);
    return plugins_;
}

bool SpiClient::HasImagePlugins() {
    std::lock_guard<std::mutex> lk(sets_);
    return hasImage_;
}

bool SpiClient::IsImageExt(const std::wstring& ext) {
    std::lock_guard<std::mutex> lk(sets_);
    return imgExt_.count(ext) != 0;
}

bool SpiClient::IsArchiveExt(const std::wstring& ext) {
    std::lock_guard<std::mutex> lk(sets_);
    return arcExt_.count(ext) != 0;
}

std::vector<std::wstring> SpiClient::AllExts() {
    std::lock_guard<std::mutex> lk(sets_);
    std::vector<std::wstring> v(imgExt_.begin(), imgExt_.end());
    v.insert(v.end(), arcExt_.begin(), arcExt_.end());
    return v;
}

ImagePtr SpiClient::RecvImageLocked(std::wstring* err) {
    Header h;
    if (!ReadAll(rd_, &h, sizeof h)) { CrashLocked(err); return nullptr; }
    if (h.code != ST_OK) {
        if (h.len > (1u << 20)) { CrashLocked(err); return nullptr; }
        std::string msg((size_t)h.len, '\0');
        if (h.len && !ReadAll(rd_, &msg[0], h.len)) { CrashLocked(err); return nullptr; }
        if (err) *err = HostMessage(msg);
        return nullptr;
    }
    uint32_t wh[2];
    if (h.len < 8 || !ReadAll(rd_, wh, 8)) { CrashLocked(err); return nullptr; }
    uint64_t need = 8 + (uint64_t)wh[0] * wh[1] * 4;
    // (a size no decoder may create, or a length that does not match it: the host is not trusted)
    if (!ImageSizeOk(wh[0], wh[1]) || need != h.len) {
        CrashLocked(err);
        return nullptr;
    }
    ImagePtr img = Image::Create((int)wh[0], (int)wh[1]);
    if (!img) {
        // Not enough memory (or over the memory limit): discard the pixels from the pipe.
        std::vector<uint8_t> scratch(1 << 20);
        uint64_t left = need - 8;
        while (left > 0) {
            uint64_t n = std::min<uint64_t>(left, scratch.size());
            if (!ReadAll(rd_, scratch.data(), n)) { CrashLocked(err); return nullptr; }
            left -= n;
        }
        if (err) *err = T("err.no_memory");
        return nullptr;
    }
    if (!ReadAll(rd_, img->px, need - 8)) { CrashLocked(err); return nullptr; }
    return img;
}

ImagePtr SpiClient::DecodeFile(const std::wstring& path, std::wstring* err) {
    std::lock_guard<std::mutex> lk(io_);
    if (!EnsureLocked(err)) return nullptr;
    Writer w;
    w.str(WToU8(path));
    if (!SendLocked(CMD_DECODE_FILE, w.b.data(), w.b.size())) { CrashLocked(err); return nullptr; }
    return RecvImageLocked(err);
}

ImagePtr SpiClient::DecodeMem(const std::wstring& nameHint, const void* data, size_t len, std::wstring* err) {
    if (len == 0 || len > kMaxPayload - 4096) { if (err) *err = T("err.bad_size"); return nullptr; }
    std::lock_guard<std::mutex> lk(io_);
    if (!EnsureLocked(err)) return nullptr;
    Writer w;
    w.str(WToU8(nameHint));
    if (!SendLocked(CMD_DECODE_MEM, w.b.data(), w.b.size(), data, len)) { CrashLocked(err); return nullptr; }
    return RecvImageLocked(err);
}

bool SpiClient::ArchiveList(const std::wstring& path, std::vector<ArcEntry>& out, std::wstring* err) {
    std::lock_guard<std::mutex> lk(io_);
    if (!EnsureLocked(err)) return false;
    Writer w;
    w.str(WToU8(path));
    uint32_t st = 0;
    std::vector<uint8_t> resp;
    if (!SendLocked(CMD_ARC_LIST, w.b.data(), w.b.size()) || !RecvSmallLocked(st, resp)) {
        CrashLocked(err);
        return false;
    }
    if (st != ST_OK) {
        if (err) *err = HostMessage(std::string(resp.begin(), resp.end()));
        return false;
    }
    Reader r(resp.data(), resp.size());
    uint32_t n = r.u32();
    out.clear();
    for (uint32_t i = 0; i < n && r.ok; i++) {
        ArcEntry e;
        e.pos = r.u32();
        e.size = r.u32();
        e.time = r.u32();
        e.name = U8ToW(r.str());
        if (r.ok) out.push_back(std::move(e));
    }
    return true;
}

bool SpiClient::ArchiveGet(const std::wstring& path, uint32_t pos, std::vector<uint8_t>& out, std::wstring* err) {
    std::lock_guard<std::mutex> lk(io_);
    if (!EnsureLocked(err)) return false;
    Writer w;
    w.str(WToU8(path));
    w.u32(pos);
    uint32_t st = 0;
    if (!SendLocked(CMD_ARC_GET, w.b.data(), w.b.size()) || !RecvSmallLocked(st, out)) {
        CrashLocked(err);
        return false;
    }
    if (st != ST_OK) {
        if (err) *err = HostMessage(std::string(out.begin(), out.end()));
        out.clear();
        return false;
    }
    return true;
}
