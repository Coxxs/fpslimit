/*
 * version_fpslimit.cpp - Universal version.dll proxy FPS limiter (DX11/DX12 DXGI + D3D9)
 *
 * Pure Win32 / DXGI implementation (no Mono/engine-specific hooks; works on Unity Mono,
 * Unity IL2CPP, Unreal, and any DX11/DX12/DX9 game):
 *   1. Hooks IDXGISwapChain::Present/Present1 and IDirect3DDevice9::Present to enforce a
 *      stable frame cap via a high-resolution WaitableTimer (immune to Win11 occluded-window
 *      Sleep throttling) when Windows Graphics Capture (Magpie/LS) breaks VSync blocking.
 *   2. Hooks Win32 refresh-rate queries via IAT (QueryDisplayConfig, EnumDisplaySettingsW/A,
 *      GetDeviceCaps(VREFRESH)) and IDXGISwapChain::GetFrameStatistics so engines with VSync
 *      deltaTime snapping (e.g. Unity 2020.2+ on 120Hz displays) see the target refresh rate
 *      instead of snapping Time.deltaTime to 1/120s (0.5x slow motion).
 *
 * Optional config ("fpslimit.ini" next to version.dll):
 *   [Settings]
 *   FPS=60        ; Target FPS (default 60; set 0 to disable)
 *
 * Build (MSVC x86 Native Tools for 32-bit games, x64 Native Tools for 64-bit games):
 *   cl /nologo /O2 /MT /W4 /EHsc /LD version_fpslimit.cpp /Fe:version.dll /link /OPT:REF /OPT:ICF
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d3d9.h>
#include <mmsystem.h>
#include <tlhelp32.h>
#include <intrin.h>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")

#if defined(_M_IX86)
#define EXP(name, bytes, ord) __pragma(comment(linker, "/export:" #name "=_P_" #name "@" #bytes ",@" #ord))
#else
#define EXP(name, bytes, ord) __pragma(comment(linker, "/export:" #name "=P_" #name ",@" #ord))
#endif

namespace {

HMODULE g_hSelf = nullptr;
std::atomic<bool> g_stop{false};
HANDLE g_thread = nullptr;
INIT_ONCE g_verOnce = INIT_ONCE_STATIC_INIT;
HMODULE g_realVer = nullptr;
double g_targetFps = 60.0;

BOOL CALLBACK LoadRealVersion(PINIT_ONCE, PVOID, PVOID*) {
    wchar_t path[MAX_PATH]{};
    UINT n = GetSystemDirectoryW(path, MAX_PATH);
    if (n == 0 || n + 16 >= MAX_PATH) return FALSE;
    wcscat_s(path, L"\\version.dll");
    g_realVer = LoadLibraryW(path);
    return g_realVer != nullptr;
}

FARPROC ResolveVer(const char* name) {
    InitOnceExecuteOnce(&g_verOnce, LoadRealVersion, nullptr, nullptr);
    return g_realVer ? GetProcAddress(g_realVer, name) : nullptr;
}

double LoadTargetFps() {
    wchar_t ini[MAX_PATH]{};
    DWORD n = GetModuleFileNameW(g_hSelf, ini, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        if (wchar_t* slash = wcsrchr(ini, L'\\')) {
            wcscpy_s(slash + 1, MAX_PATH - static_cast<size_t>(slash + 1 - ini), L"fpslimit.ini");
            wchar_t buf[64]{};
            if (GetPrivateProfileStringW(L"Settings", L"FPS", L"", buf, 64, ini) > 0) {
                double v = _wtof(buf);
                if (v >= 0.0 && v <= 1000.0) return v;
            }
        }
    }
    return 60.0;
}

// ============================================================
// High-precision Frame Limiter
// ============================================================
struct FrameLimiter {
    LONGLONG freq = 0, target = 0, next = 0;
    HANDLE timer = nullptr;
    bool enabled = false, boosted = false;

    void Init(double fps) {
        if (fps <= 0.0) return;
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        freq = f.QuadPart;
        target = static_cast<LONGLONG>(static_cast<double>(freq) / fps);
        enabled = (target > 0);
        if (enabled) {
            PROCESS_POWER_THROTTLING_STATE pts{};
            pts.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
            pts.ControlMask = 0x4; // PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
            pts.StateMask = 0;
            SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &pts, sizeof(pts));

            timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /*HIGH_RESOLUTION*/, TIMER_ALL_ACCESS);
            if (!timer) { timeBeginPeriod(1); boosted = true; }
        }
    }

    void Shutdown() {
        if (timer) { CloseHandle(timer); timer = nullptr; }
        if (boosted) { timeEndPeriod(1); boosted = false; }
    }

    void Wait() {
        if (!enabled) return;
        LARGE_INTEGER li{};
        QueryPerformanceCounter(&li);
        LONGLONG now = li.QuadPart;
        if (next == 0) { next = now + target; return; }

        if (now < next) {
            double us = static_cast<double>(next - now) * 1000000.0 / static_cast<double>(freq);
            if (us > 2000.0) {
                if (timer) {
                    LARGE_INTEGER due{};
                    due.QuadPart = -static_cast<LONGLONG>((us - 1500.0) * 10.0);
                    if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
                        WaitForSingleObject(timer, INFINITE);
                    }
                } else {
                    DWORD s = static_cast<DWORD>((us - 1500.0) / 1000.0);
                    if (s > 0) Sleep(s);
                }
            }
            for (;;) {
                QueryPerformanceCounter(&li);
                now = li.QuadPart;
                if (now >= next) break;
                _mm_pause();
            }
            next += target;
            if (now > next) next = now + target;
        } else {
            next = now + target;
        }
    }
} g_lim;

// ============================================================
// Win32 Refresh-Rate API IAT Hooks (prevents VSync deltaTime snapping mismatch)
// ============================================================
LONG WINAPI HookQueryDisplayConfig(UINT32 flags, UINT32* numPath, DISPLAYCONFIG_PATH_INFO* paths,
                                   UINT32* numMode, DISPLAYCONFIG_MODE_INFO* modes, DISPLAYCONFIG_TOPOLOGY_ID* topo) {
    LONG res = QueryDisplayConfig(flags, numPath, paths, numMode, modes, topo);
    if (res == ERROR_SUCCESS && paths && numPath && g_targetFps > 0.0) {
        UINT32 capNum = static_cast<UINT32>(std::llround(g_targetFps * 1000.0));
        for (UINT32 i = 0; i < *numPath; ++i) {
            auto& rr = paths[i].targetInfo.refreshRate;
            if (rr.Denominator > 0 && static_cast<double>(rr.Numerator) / rr.Denominator > g_targetFps) {
                rr.Numerator = capNum;
                rr.Denominator = 1000;
            }
        }
    }
    return res;
}

BOOL WINAPI HookEnumDisplaySettingsW(LPCWSTR dev, DWORD modeNum, DEVMODEW* dm) {
    BOOL ok = EnumDisplaySettingsW(dev, modeNum, dm);
    if (ok && dm && g_targetFps > 0.0 && (dm->dmFields & DM_DISPLAYFREQUENCY)) {
        DWORD cap = static_cast<DWORD>(std::llround(g_targetFps));
        if (dm->dmDisplayFrequency > cap) dm->dmDisplayFrequency = cap;
    }
    return ok;
}

BOOL WINAPI HookEnumDisplaySettingsA(LPCSTR dev, DWORD modeNum, DEVMODEA* dm) {
    BOOL ok = EnumDisplaySettingsA(dev, modeNum, dm);
    if (ok && dm && g_targetFps > 0.0 && (dm->dmFields & DM_DISPLAYFREQUENCY)) {
        DWORD cap = static_cast<DWORD>(std::llround(g_targetFps));
        if (dm->dmDisplayFrequency > cap) dm->dmDisplayFrequency = cap;
    }
    return ok;
}

BOOL WINAPI HookEnumDisplaySettingsExW(LPCWSTR dev, DWORD modeNum, DEVMODEW* dm, DWORD flags) {
    BOOL ok = EnumDisplaySettingsExW(dev, modeNum, dm, flags);
    if (ok && dm && g_targetFps > 0.0 && (dm->dmFields & DM_DISPLAYFREQUENCY)) {
        DWORD cap = static_cast<DWORD>(std::llround(g_targetFps));
        if (dm->dmDisplayFrequency > cap) dm->dmDisplayFrequency = cap;
    }
    return ok;
}

int WINAPI HookGetDeviceCaps(HDC hdc, int index) {
    int val = GetDeviceCaps(hdc, index);
    if (index == VREFRESH && g_targetFps > 0.0) {
        int cap = static_cast<int>(std::llround(g_targetFps));
        if (val > cap) return cap;
    }
    return val;
}

void PatchModuleIAT(HMODULE mod) {
    if (!mod || mod == g_hSelf) return;
    auto* base = reinterpret_cast<BYTE*>(mod);
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return;

    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress || !dir.Size) return;

    auto* desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
    for (; desc->Name; ++desc) {
        const char* dll = reinterpret_cast<const char*>(base + desc->Name);
        bool isUser = (_stricmp(dll, "USER32.dll") == 0);
        bool isGdi  = (_stricmp(dll, "GDI32.dll") == 0);
        if (!isUser && !isGdi) continue;

        auto* origThunk = reinterpret_cast<IMAGE_THUNK_DATA*>(base + (desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk));
        auto* iatThunk  = reinterpret_cast<IMAGE_THUNK_DATA*>(base + desc->FirstThunk);
        for (; origThunk->u1.AddressOfData; ++origThunk, ++iatThunk) {
            if (IMAGE_SNAP_BY_ORDINAL(origThunk->u1.Ordinal)) continue;
            auto* imp = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + origThunk->u1.AddressOfData);
            const char* fn = reinterpret_cast<const char*>(imp->Name);

            void* replacement = nullptr;
            if (isUser) {
                if (strcmp(fn, "QueryDisplayConfig") == 0)       replacement = reinterpret_cast<void*>(&HookQueryDisplayConfig);
                else if (strcmp(fn, "EnumDisplaySettingsW") == 0) replacement = reinterpret_cast<void*>(&HookEnumDisplaySettingsW);
                else if (strcmp(fn, "EnumDisplaySettingsA") == 0) replacement = reinterpret_cast<void*>(&HookEnumDisplaySettingsA);
                else if (strcmp(fn, "EnumDisplaySettingsExW") == 0) replacement = reinterpret_cast<void*>(&HookEnumDisplaySettingsExW);
            } else if (isGdi) {
                if (strcmp(fn, "GetDeviceCaps") == 0)             replacement = reinterpret_cast<void*>(&HookGetDeviceCaps);
            }

            if (replacement && reinterpret_cast<void*>(iatThunk->u1.Function) != replacement) {
                DWORD old = 0;
                if (VirtualProtect(&iatThunk->u1.Function, sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) {
                    iatThunk->u1.Function = reinterpret_cast<ULONG_PTR>(replacement);
                    VirtualProtect(&iatThunk->u1.Function, sizeof(void*), old, &old);
                }
            }
        }
    }
}

void PatchRefreshRateIATs(bool allModules) {
    PatchModuleIAT(GetModuleHandleW(nullptr));
    if (HMODULE u = GetModuleHandleW(L"UnityPlayer.dll")) PatchModuleIAT(u);
    if (!allModules) return;

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) return;
    wchar_t winDir[MAX_PATH]{};
    UINT winLen = GetWindowsDirectoryW(winDir, MAX_PATH);
    MODULEENTRY32W me{sizeof(me)};
    if (Module32FirstW(snap, &me)) {
        do {
            if (winLen > 0 && _wcsnicmp(me.szExePath, winDir, winLen) == 0) continue;
            PatchModuleIAT(me.hModule);
        } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
}

// ============================================================
// DXGI + D3D9 Present & GetFrameStatistics VTable Hooks
// ============================================================
thread_local bool t_inPresent = false;
using FnPresent  = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using FnPresent1 = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using FnD3D9Pres = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);

struct DxgiEntry { void** vt; FnPresent origP; FnPresent1 origP1; };
DxgiEntry g_dxgi[8]{};
std::atomic<int> g_dxgiCount{0};
FnD3D9Pres g_origD3D9 = nullptr;

DxgiEntry* FindDxgi(void* pSwap) {
    void** vt = *reinterpret_cast<void***>(pSwap);
    int n = g_dxgiCount.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i) if (g_dxgi[i].vt == vt) return &g_dxgi[i];
    return n > 0 ? &g_dxgi[0] : nullptr;
}

HRESULT STDMETHODCALLTYPE HookPresent(IDXGISwapChain* s, UINT sync, UINT flags) {
    auto* e = FindDxgi(s);
    if (!e || !e->origP) return E_FAIL;
    if (flags & DXGI_PRESENT_TEST) return e->origP(s, sync, flags);

    bool top = !t_inPresent;
    if (top) t_inPresent = true;
    HRESULT hr = e->origP(s, g_lim.enabled ? 0 : sync, flags);
    if (top) { g_lim.Wait(); t_inPresent = false; }
    return hr;
}

HRESULT STDMETHODCALLTYPE HookPresent1(IDXGISwapChain1* s, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* p) {
    auto* e = FindDxgi(s);
    if (!e || !e->origP1) return E_FAIL;
    if (flags & DXGI_PRESENT_TEST) return e->origP1(s, sync, flags, p);

    bool top = !t_inPresent;
    if (top) t_inPresent = true;
    HRESULT hr = e->origP1(s, g_lim.enabled ? 0 : sync, flags, p);
    if (top) { g_lim.Wait(); t_inPresent = false; }
    return hr;
}

HRESULT STDMETHODCALLTYPE HookGetFrameStatistics(IDXGISwapChain*, DXGI_FRAME_STATISTICS*) {
    return DXGI_ERROR_FRAME_STATISTICS_DISJOINT;
}

HRESULT STDMETHODCALLTYPE HookD3D9Present(IDirect3DDevice9* d, const RECT* a, const RECT* b, HWND c, const RGNDATA* e) {
    if (!g_origD3D9) return E_FAIL;
    bool top = !t_inPresent;
    if (top) t_inPresent = true;
    HRESULT hr = g_origD3D9(d, a, b, c, e);
    if (top) { g_lim.Wait(); t_inPresent = false; }
    return hr;
}

bool PatchSlot(void** vt, int idx, void* fn, void** orig = nullptr) {
    if (!vt || !vt[idx] || vt[idx] == fn) return false;
    DWORD old = 0;
    if (!VirtualProtect(&vt[idx], sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) return false;
    if (orig) *orig = vt[idx];
    vt[idx] = fn;
    VirtualProtect(&vt[idx], sizeof(void*), old, &old);
    return true;
}

void RegisterSwapChain(IDXGISwapChain* sc) {
    void** vt = *reinterpret_cast<void***>(sc);
    int n = g_dxgiCount.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i) if (g_dxgi[i].vt == vt) return;
    if (n >= 8) return;

    DxgiEntry e{vt, reinterpret_cast<FnPresent>(vt[8]), nullptr};
    IDXGISwapChain1* sc1 = nullptr;
    if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain1), reinterpret_cast<void**>(&sc1))) && sc1) {
        if (*reinterpret_cast<void***>(sc1) == vt) e.origP1 = reinterpret_cast<FnPresent1>(vt[22]);
        sc1->Release();
    }
    g_dxgi[n] = e;
    g_dxgiCount.store(n + 1, std::memory_order_release);
    PatchSlot(vt, 8, reinterpret_cast<void*>(&HookPresent));
    PatchSlot(vt, 16, reinterpret_cast<void*>(&HookGetFrameStatistics));
    if (e.origP1) PatchSlot(vt, 22, reinterpret_cast<void*>(&HookPresent1));
}

HWND MakeDummyWnd(const wchar_t* cls) {
    WNDCLASSEXW wc{sizeof(wc), 0, DefWindowProcW, 0, 0, g_hSelf, nullptr, nullptr, nullptr, nullptr, cls, nullptr};
    RegisterClassExW(&wc);
    return CreateWindowExW(0, cls, L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr, g_hSelf, nullptr);
}

bool HookDXGI() {
    HMODULE m = GetModuleHandleW(L"d3d11.dll");
    if (!m) m = LoadLibraryW(L"d3d11.dll");
    auto fn = m ? reinterpret_cast<PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN>(GetProcAddress(m, "D3D11CreateDeviceAndSwapChain")) : nullptr;
    if (!fn) return false;

    HWND w = MakeDummyWnd(L"FpsLimDXGI");
    if (!w) return false;
    bool ok = false;
    for (DXGI_SWAP_EFFECT eff : {DXGI_SWAP_EFFECT_DISCARD, DXGI_SWAP_EFFECT_FLIP_DISCARD}) {
        DXGI_SWAP_CHAIN_DESC sd{};
        sd.BufferCount = (eff == DXGI_SWAP_EFFECT_FLIP_DISCARD) ? 2 : 1;
        sd.BufferDesc = {64, 64, {}, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED, DXGI_MODE_SCALING_UNSPECIFIED};
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.OutputWindow = w; sd.SampleDesc.Count = 1; sd.Windowed = TRUE; sd.SwapEffect = eff;
        for (D3D_DRIVER_TYPE drv : {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP}) {
            IDXGISwapChain* sc = nullptr; ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr; D3D_FEATURE_LEVEL fl{};
            if (SUCCEEDED(fn(nullptr, drv, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &dev, &fl, &ctx)) && sc) {
                RegisterSwapChain(sc);
                ok = true;
                sc->Release(); if (ctx) ctx->Release(); if (dev) dev->Release();
                break;
            }
        }
    }
    DestroyWindow(w);
    UnregisterClassW(L"FpsLimDXGI", g_hSelf);
    return ok;
}

bool HookD3D9() {
    HMODULE m = GetModuleHandleW(L"d3d9.dll");
    using FnC9 = IDirect3D9*(WINAPI*)(UINT);
    auto fn = m ? reinterpret_cast<FnC9>(GetProcAddress(m, "Direct3DCreate9")) : nullptr;
    IDirect3D9* d3d = fn ? fn(D3D_SDK_VERSION) : nullptr;
    if (!d3d) return false;

    HWND w = MakeDummyWnd(L"FpsLimD3D9");
    D3DPRESENT_PARAMETERS pp{64, 64, D3DFMT_UNKNOWN, 0, D3DMULTISAMPLE_NONE, 0, D3DSWAPEFFECT_DISCARD, w, TRUE};
    IDirect3DDevice9* dev = nullptr;
    bool ok = false;
    if (w && SUCCEEDED(d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, w,
            D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_DISABLE_DRIVER_MANAGEMENT, &pp, &dev)) && dev) {
        void* orig = nullptr;
        if (PatchSlot(*reinterpret_cast<void***>(dev), 17, reinterpret_cast<void*>(&HookD3D9Present), &orig)) {
            g_origD3D9 = reinterpret_cast<FnD3D9Pres>(orig);
            ok = true;
        }
        dev->Release();
    }
    d3d->Release();
    if (w) DestroyWindow(w);
    UnregisterClassW(L"FpsLimD3D9", g_hSelf);
    return ok;
}

DWORD WINAPI InitThread(LPVOID) {
    wchar_t exe[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exe, MAX_PATH)) {
        const wchar_t* base = wcsrchr(exe, L'\\');
        base = base ? base + 1 : exe;
        if (_wcsicmp(base, L"UnityCrashHandler32.exe") == 0 || _wcsicmp(base, L"UnityCrashHandler64.exe") == 0) return 0;
    }

    if (g_targetFps <= 0.0) return 0;
    g_lim.Init(g_targetFps);

    bool dxgi = false, d3d9 = false;
    for (int i = 0; i < 600 && !g_stop.load(std::memory_order_acquire); ++i) {
        PatchRefreshRateIATs(true);
        if (!dxgi && (GetModuleHandleW(L"dxgi.dll") || GetModuleHandleW(L"d3d11.dll"))) dxgi = HookDXGI();
        if (!d3d9 && GetModuleHandleW(L"d3d9.dll")) d3d9 = HookD3D9();
        if (dxgi && i > 40) break;
        Sleep(50);
    }
    return 0;
}

} // namespace

#define PROXY(ret, name, bytes, ord, sig, call) \
    EXP(name, bytes, ord) \
    extern "C" ret WINAPI P_##name sig { \
        static auto fn = reinterpret_cast<ret(WINAPI*)sig>(ResolveVer(#name)); \
        return fn ? fn call : static_cast<ret>(0); \
    }

PROXY(BOOL,  GetFileVersionInfoA,          16,  1, (LPCSTR a, DWORD b, DWORD c, LPVOID d), (a,b,c,d))
PROXY(BOOL,  GetFileVersionInfoByHandle,   16,  2, (DWORD a, HANDLE b, LPVOID* c, LPDWORD d), (a,b,c,d))
PROXY(BOOL,  GetFileVersionInfoExA,        20,  3, (DWORD a, LPCSTR b, DWORD c, DWORD d, LPVOID e), (a,b,c,d,e))
PROXY(BOOL,  GetFileVersionInfoExW,        20,  4, (DWORD a, LPCWSTR b, DWORD c, DWORD d, LPVOID e), (a,b,c,d,e))
PROXY(DWORD, GetFileVersionInfoSizeA,       8,  5, (LPCSTR a, LPDWORD b), (a,b))
PROXY(DWORD, GetFileVersionInfoSizeExA,    12,  6, (DWORD a, LPCSTR b, LPDWORD c), (a,b,c))
PROXY(DWORD, GetFileVersionInfoSizeExW,    12,  7, (DWORD a, LPCWSTR b, LPDWORD c), (a,b,c))
PROXY(DWORD, GetFileVersionInfoSizeW,       8,  8, (LPCWSTR a, LPDWORD b), (a,b))
PROXY(BOOL,  GetFileVersionInfoW,          16,  9, (LPCWSTR a, DWORD b, DWORD c, LPVOID d), (a,b,c,d))
PROXY(DWORD, VerFindFileA,                 32, 10, (DWORD a, LPCSTR b, LPCSTR c, LPCSTR d, LPSTR e, PUINT f, LPSTR g, PUINT h), (a,b,c,d,e,f,g,h))
PROXY(DWORD, VerFindFileW,                 32, 11, (DWORD a, LPCWSTR b, LPCWSTR c, LPCWSTR d, LPWSTR e, PUINT f, LPWSTR g, PUINT h), (a,b,c,d,e,f,g,h))
PROXY(DWORD, VerInstallFileA,              32, 12, (DWORD a, LPCSTR b, LPCSTR c, LPCSTR d, LPCSTR e, LPCSTR f, LPSTR g, PUINT h), (a,b,c,d,e,f,g,h))
PROXY(DWORD, VerInstallFileW,              32, 13, (DWORD a, LPCWSTR b, LPCWSTR c, LPCWSTR d, LPCWSTR e, LPCWSTR f, LPWSTR g, PUINT h), (a,b,c,d,e,f,g,h))
PROXY(DWORD, VerLanguageNameA,             12, 14, (DWORD a, LPSTR b, DWORD c), (a,b,c))
PROXY(DWORD, VerLanguageNameW,             12, 15, (DWORD a, LPCWSTR b, DWORD c), (a,b,c))
PROXY(BOOL,  VerQueryValueA,               16, 16, (LPCVOID a, LPCSTR b, LPVOID* c, PUINT d), (a,b,c,d))
PROXY(BOOL,  VerQueryValueW,               16, 17, (LPCVOID a, LPCWSTR b, LPVOID* c, PUINT d), (a,b,c,d))

BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_hSelf = h;
        DisableThreadLibraryCalls(h);
        g_targetFps = LoadTargetFps();
        if (g_targetFps > 0.0) {
            PatchRefreshRateIATs(false); // Patch immediately before engine DLLs initialize!
            g_thread = CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr);
        }
    } else if (reason == DLL_PROCESS_DETACH) {
        g_stop.store(true, std::memory_order_release);
        if (g_thread) { CloseHandle(g_thread); g_thread = nullptr; }
        g_lim.Shutdown();
    }
    return TRUE;
}
