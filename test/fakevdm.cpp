// Fake virtual desktop manager (IVirtualDesktopManager) for testing under Wine, which has none.
// Windows whose HWND (hex) is listed in HKCU\Software\FakeVDM "Other" (REG_SZ, ";"-separated) count
// as being on another virtual desktop; all others are on the current one.
//   python3 -m ziglang c++ -target x86_64-windows-gnu -shared -O2 fakevdm.cpp -o fakevdm.dll -lole32 -luuid -ladvapi32
//   wine reg add 'HKLM\Software\Classes\CLSID\{AA509086-5CA9-4C25-8F95-589D3C07B48A}\InprocServer32' /ve /d 'Z:\path\fakevdm.dll' /f /reg:64
//   wine reg add 'HKLM\Software\Classes\CLSID\{AA509086-5CA9-4C25-8F95-589D3C07B48A}\InprocServer32' /v ThreadingModel /d Both /f /reg:64
//   wine reg add 'HKCU\Software\FakeVDM' /v Other /d '1006c;40098' /f
// Remove the CLSID key again afterwards (wine reg delete ... /f /reg:64).
#include <windows.h>
#include <shobjidl.h>
#include <stdio.h>
#include <string>
static LONG g_refs = 0;
static bool Listed(HWND h) {
    wchar_t buf[4096] = {}; DWORD sz = sizeof buf;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\FakeVDM", L"Other", RRF_RT_REG_SZ, nullptr, buf, &sz) != ERROR_SUCCESS) return false;
    wchar_t me[32]; swprintf(me, 32, L";%llx;", (unsigned long long)(ULONG_PTR)h);
    std::wstring s = std::wstring(L";") + buf + L";";
    return s.find(me) != std::wstring::npos;
}
struct VDM : IVirtualDesktopManager {
    LONG ref = 1;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID r, void** p) override {
        if (r == IID_IUnknown || r == IID_IVirtualDesktopManager) { *p = this; AddRef(); return S_OK; }
        *p = nullptr; return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&ref); }
    ULONG STDMETHODCALLTYPE Release() override { LONG r = InterlockedDecrement(&ref); if (!r) delete this; return r; }
    HRESULT STDMETHODCALLTYPE IsWindowOnCurrentVirtualDesktop(HWND h, BOOL* on) override { *on = !Listed(h); return S_OK; }
    HRESULT STDMETHODCALLTYPE GetWindowDesktopId(HWND, GUID* g) override { *g = GUID{}; return S_OK; }
    HRESULT STDMETHODCALLTYPE MoveWindowToDesktop(HWND, REFGUID) override { return E_NOTIMPL; }
};
struct Factory : IClassFactory {
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID r, void** p) override {
        if (r == IID_IUnknown || r == IID_IClassFactory) { *p = this; return S_OK; } *p = nullptr; return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* o, REFIID r, void** p) override {
        if (o) return CLASS_E_NOAGGREGATION; VDM* v = new VDM; HRESULT hr = v->QueryInterface(r, p); v->Release(); return hr; }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL) override { return S_OK; }
};
static Factory g_f;
extern "C" __declspec(dllexport) HRESULT STDAPICALLTYPE DllGetClassObject(REFCLSID c, REFIID r, void** p) {
    if (c != CLSID_VirtualDesktopManager) return CLASS_E_CLASSNOTAVAILABLE; return g_f.QueryInterface(r, p); }
extern "C" __declspec(dllexport) HRESULT STDAPICALLTYPE DllCanUnloadNow() { return S_FALSE; }
