// NODIX r139: 32-bit DX10 / DX11 games (dxgi.dll beside the game).
//
// OptiScaler is 64-bit, so it cannot run inside a 32-bit game. As for 32-bit DX9 games (d3d9_x86), the game's
// picture goes out to NODIX_Host64.exe, which runs OptiScaler and Super Motion and presents in a window over the
// game's. This proxy:
//   - forwards every dxgi.dll export to Windows' own (SysWOW64) dxgi.dll;
//   - catches the swap chains the game makes (IDXGIFactory::CreateSwapChain / CreateSwapChainForHwnd; DX10's and
//     DX11's "AndSwapChain" functions go through them too);
//   - at each Present copies the back buffer into a texture shared with the host (a DX10 device answers as a DX11
//     device - tools\dx_test showed it - so one DX11 path serves both), or, if the host cannot open it, through the
//     shared-memory ring as the DX9 bridge does;
//   - keeps the game windowed (exclusive fullscreen becomes a borderless window), so the host's window can be on top.
// The IPC is the DX9 bridge's (shared_dx9_ipc.h): the host does not need to know which API the game uses.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d10_1.h>
#include <d3d10.h>
#include <d3d11.h>
#include <dxgi1_2.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

#include "shared_dx9_ipc.h"
#include "vtable_clean.h" // NODIX r139b: the loop breaker (dxgi's own functions, read from dxgi.dll's file)

// ---------------------------------------------------------------------------------------------------------------
// Windows' dxgi.dll and the exports passed straight on
// ---------------------------------------------------------------------------------------------------------------
namespace
{
HMODULE g_self = nullptr;
HMODULE g_real = nullptr;
std::wstring g_moduleDir;
std::wstring g_gameExeName;

CRITICAL_SECTION g_logCs;
bool g_logCsInited = false;
HANDLE g_logFile = INVALID_HANDLE_VALUE;

void LogLine(const char* fmt, ...)
{
    if (!g_logCsInited)
        return;
    EnterCriticalSection(&g_logCs);
    if (g_logFile == INVALID_HANDLE_VALUE && !g_moduleDir.empty())
    {
        const std::wstring logPath = g_moduleDir + L"\\NODIX_dxgi_x86.log";
        g_logFile = CreateFileW(logPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    if (g_logFile != INVALID_HANDLE_VALUE)
    {
        SYSTEMTIME st {};
        GetLocalTime(&st);
        char msg[1024] = {};
        va_list ap;
        va_start(ap, fmt);
        vsnprintf_s(msg, sizeof(msg), _TRUNCATE, fmt, ap);
        va_end(ap);
        char line[1200] = {};
        const int len = _snprintf_s(line, sizeof(line), _TRUNCATE, "[%02u:%02u:%02u.%03u] %s\r\n", st.wHour, st.wMinute,
                                    st.wSecond, st.wMilliseconds, msg);
        if (len > 0)
        {
            DWORD written = 0;
            WriteFile(g_logFile, line, static_cast<DWORD>(len), &written, nullptr);
        }
    }
    LeaveCriticalSection(&g_logCs);
}

void InitPaths(HMODULE selfMod)
{
    wchar_t modPath[MAX_PATH] = {};
    if (GetModuleFileNameW(selfMod, modPath, MAX_PATH) > 0)
    {
        std::wstring s(modPath);
        const size_t slash = s.find_last_of(L"\\/");
        if (slash != std::wstring::npos)
            g_moduleDir = s.substr(0, slash);
    }
    wchar_t exePath[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) > 0)
    {
        std::wstring s(exePath);
        const size_t slash = s.find_last_of(L"\\/");
        g_gameExeName = (slash != std::wstring::npos) ? s.substr(slash + 1) : s;
    }
}
} // namespace

// The order is the .def file's: g_fn[i] is the export of that index.
static const char* const kExportNames[] = {
    "ApplyCompatResolutionQuirking", "CompatString", "CompatValue", "DXGIDumpJournal", "PIXBeginCapture",
    "PIXEndCapture", "PIXGetCaptureState", "SetAppCompatStringPointer", "UpdateHMDEmulationStatus",
    "CreateDXGIFactory1", "CreateDXGIFactory2", "CreateDXGIFactory", "DXGID3D10CreateDevice",
    "DXGID3D10CreateLayeredDevice", "DXGID3D10GetLayeredDeviceSize", "DXGID3D10RegisterLayers",
    "DXGIDeclareAdapterRemovalSupport", "DXGIDisableVBlankVirtualization", "DXGIGetDebugInterface1",
    "DXGIReportAdapterConfiguration",
};
constexpr int kExportCount = static_cast<int>(sizeof(kExportNames) / sizeof(kExportNames[0]));
extern "C" void* g_fn[kExportCount] = {};

void ReplayAppCompatString(); // NODIX r139 (below)
extern "C" void __cdecl EnsureRealDxgi()
{
    if (g_real != nullptr)
        return;
    // NODIX r139: nothing of the C runtime here. Windows' compatibility shims (AcGenral, for a game that has them -
    // Tomb Raider 2013) call dxgi's Compat* exports while this DLL is still being loaded, before its DllMain and its
    // runtime have started: a std::wstring here took the heap's lock before it existed (0xC0000005 in ntdll, the game
    // closed at once). LogLine does nothing until DllMain has run.
    wchar_t path[MAX_PATH] = {};
    const UINT n = GetSystemDirectoryW(path, MAX_PATH); // (SysWOW64 for a 32-bit process)
    if (n == 0 || n > MAX_PATH - 16)
        return;
    lstrcatW(path, L"\\dxgi.dll");
    HMODULE m = LoadLibraryW(path);
    if (m == nullptr)
    {
        LogLine("ERROR: Windows' dxgi.dll could not be loaded from %ls (err=%lu)", path, GetLastError());
        return;
    }
    for (int i = 0; i < kExportCount; ++i)
        g_fn[i] = reinterpret_cast<void*>(GetProcAddress(m, kExportNames[i]));
    g_real = m;
    LogLine("Windows' dxgi.dll loaded (%ls)", path);
    ReplayAppCompatString();
}

// ---- NODIX r139: the exports Windows' compatibility shims call (AcGenral, for a game listed in the compatibility
// database - Tomb Raider 2013). They come while this DLL is still being loaded, when Windows' dxgi.dll cannot be loaded
// yet (LoadLibrary fails inside that loader call): a plain pass-through then jumped to nothing (eip 0). Each is now a
// function of its own with Windows' own signature (stdcall; ret 8 / 8 / 4 in SysWOW64\dxgi.dll): on to Windows'
// function when it is there; otherwise the compat string is kept and handed over as soon as Windows' dxgi.dll is
// loaded (before the game's first factory), and the other two do nothing.
using PFN_SetAppCompatStringPointer = void(WINAPI*)(UINT_PTR, UINT_PTR);
using PFN_ApplyCompatResolutionQuirking = UINT_PTR(WINAPI*)(UINT_PTR, UINT_PTR);
using PFN_UpdateHMDEmulationStatus = UINT_PTR(WINAPI*)(UINT_PTR);
UINT_PTR g_compatArg0 = 0, g_compatArg1 = 0;
bool g_compatPending = false;

void ReplayAppCompatString()
{
    if (!g_compatPending || g_fn[7] == nullptr)
        return;
    g_compatPending = false;
    reinterpret_cast<PFN_SetAppCompatStringPointer>(g_fn[7])(g_compatArg0, g_compatArg1);
    LogLine("The compatibility shim's string (given before Windows' dxgi.dll could be loaded) handed over");
}

extern "C" void WINAPI Proxy_SetAppCompatStringPointer(UINT_PTR a0, UINT_PTR a1)
{
    EnsureRealDxgi();
    if (g_fn[7] != nullptr)
    {
        reinterpret_cast<PFN_SetAppCompatStringPointer>(g_fn[7])(a0, a1);
        return;
    }
    g_compatArg0 = a0;
    g_compatArg1 = a1;
    g_compatPending = true;
}

extern "C" UINT_PTR WINAPI Proxy_ApplyCompatResolutionQuirking(UINT_PTR a0, UINT_PTR a1)
{
    EnsureRealDxgi();
    return g_fn[0] != nullptr ? reinterpret_cast<PFN_ApplyCompatResolutionQuirking>(g_fn[0])(a0, a1) : 0;
}

extern "C" UINT_PTR WINAPI Proxy_UpdateHMDEmulationStatus(UINT_PTR a0)
{
    EnsureRealDxgi();
    return g_fn[8] != nullptr ? reinterpret_cast<PFN_UpdateHMDEmulationStatus>(g_fn[8])(a0) : 0;
}

// The exports this proxy does nothing with: straight on to Windows' function, arguments untouched.
#define NODIX_PASS(name, idx)                                                                                          \
    extern "C" __declspec(naked) void Pass_##name()                                                                   \
    {                                                                                                                  \
        __asm { pushad }                                                                                               \
        __asm { call EnsureRealDxgi }                                                                                  \
        __asm { popad }                                                                                                \
        __asm { jmp dword ptr [g_fn + idx * 4] }                                                                       \
    }
NODIX_PASS(CompatString, 1)
NODIX_PASS(CompatValue, 2)
NODIX_PASS(DXGIDumpJournal, 3)
NODIX_PASS(PIXBeginCapture, 4)
NODIX_PASS(PIXEndCapture, 5)
NODIX_PASS(PIXGetCaptureState, 6)
NODIX_PASS(DXGID3D10CreateDevice, 12)
NODIX_PASS(DXGID3D10CreateLayeredDevice, 13)
NODIX_PASS(DXGID3D10GetLayeredDeviceSize, 14)
NODIX_PASS(DXGID3D10RegisterLayers, 15)
NODIX_PASS(DXGIDeclareAdapterRemovalSupport, 16)
NODIX_PASS(DXGIDisableVBlankVirtualization, 17)
NODIX_PASS(DXGIGetDebugInterface1, 18)
NODIX_PASS(DXGIReportAdapterConfiguration, 19)

namespace
{
// ---------------------------------------------------------------------------------------------------------------
// vtable hooks
// ---------------------------------------------------------------------------------------------------------------
bool PatchVtableSlot(void* obj, size_t index, void* hookFn, void** outOrig)
{
    if (obj == nullptr || hookFn == nullptr)
        return false;
    void** vtable = *reinterpret_cast<void***>(obj);
    if (vtable == nullptr)
        return false;
    if (vtable[index] == hookFn)
        return true;
    // NODIX r139: each slot of a vtable is patched once. Every swap chain of a kind shares its vtable; an overlay that
    // hooks the same slot after us (Steam's, Epic's) keeps our function as its "original". Patched again for the next
    // swap chain, the slot pointed to us while our "original" led to that overlay, which led back to us: Release ran
    // round Steam -> NODIX -> Epic -> Steam until the stack overflowed (Tomb Raider 2013, 0xC00000FD in EOSOVH at Play).
    // Left as it is, the overlay's hook still reaches ours.
    static void** patched[64] = {};
    static int patchedCount = 0;
    for (int i = 0; i < patchedCount; ++i)
        if (patched[i] == &vtable[index])
            return true;
    if (patchedCount < 64)
        patched[patchedCount++] = &vtable[index];
    DWORD oldProt = 0;
    if (!VirtualProtect(&vtable[index], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt))
        return false;
    if (outOrig != nullptr && *outOrig == nullptr)
        *outOrig = vtable[index];
    vtable[index] = hookFn;
    VirtualProtect(&vtable[index], sizeof(void*), oldProt, &oldProt);
    return true;
}

template <typename T> void SafeRelease(T*& p)
{
    if (p != nullptr)
    {
        p->Release();
        p = nullptr;
    }
}

using PFN_CreateSwapChain = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*,
                                                        IDXGISwapChain**);
using PFN_CreateSwapChainForHwnd = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND,
                                                               const DXGI_SWAP_CHAIN_DESC1*,
                                                               const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*,
                                                               IDXGISwapChain1**);
using PFN_Present = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using PFN_Present1 = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using PFN_ResizeBuffers = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using PFN_SetFullscreenState = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, BOOL, IDXGIOutput*);
using PFN_GetFullscreenState = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, BOOL*, IDXGIOutput**);
using PFN_Release = ULONG(STDMETHODCALLTYPE*)(IUnknown*);

PFN_CreateSwapChain o_CreateSwapChain = nullptr;
PFN_CreateSwapChainForHwnd o_CreateSwapChainForHwnd = nullptr;
PFN_Present o_Present = nullptr;
PFN_Present1 o_Present1 = nullptr;
PFN_ResizeBuffers o_ResizeBuffers = nullptr;
PFN_SetFullscreenState o_SetFullscreenState = nullptr;
PFN_GetFullscreenState o_GetFullscreenState = nullptr;
PFN_Release o_SwapChainRelease = nullptr;
// NODIX r139b: dxgi's own functions as dxgi.dll's file has them in the swap chain vtable (vtable_clean.h) - called once
// to end a loop between our hooks and overlays'
PFN_Present c_Present = nullptr;
PFN_Present1 c_Present1 = nullptr;
PFN_ResizeBuffers c_ResizeBuffers = nullptr;
PFN_SetFullscreenState c_SetFullscreenState = nullptr;
PFN_GetFullscreenState c_GetFullscreenState = nullptr;

thread_local int t_inPresent = 0;

// ---------------------------------------------------------------------------------------------------------------
// The bridge to the host (one swap chain: the game's main one)
// ---------------------------------------------------------------------------------------------------------------
struct Bridge
{
    IDXGISwapChain* sc = nullptr; // (no reference: the game owns it)
    HWND hwnd = nullptr;
    UINT width = 0, height = 0;
    DXGI_FORMAT bbFormat = DXGI_FORMAT_UNKNOWN, sharedFormat = DXGI_FORMAT_UNKNOWN;
    bool gameWantsFullscreen = false;

    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    ID3D11Texture2D* shared = nullptr; // shared with the host (legacy DXGI handle)
    HANDLE sharedHandle = nullptr;
    ID3D11Texture2D* staging = nullptr; // the shared-memory route
    // A DX10 game: its commands wait in the DX10 layer until it flushes them, so the copies go through its DX10
    // device (copied through the DX11 interface, the picture was not there yet: all zeros).
    ID3D10Device* d10 = nullptr;
    ID3D10Texture2D* shared10 = nullptr;
    ID3D10Texture2D* staging10 = nullptr;
    bool useShm = false;
    bool swapRB = false; // (RGBA rows into the host's BGRA ring)

    HANDLE hCtrlMap = nullptr;
    NodixDx9Ctrl* ctrl = nullptr;
    HANDLE hEvt = nullptr;
    HANDLE hShmMap = nullptr;
    BYTE* shmBase = nullptr;
    uint32_t shmGen = 0;
    HANDLE hHostProcess = nullptr;
    bool hostLaunched = false;
    bool failed = false;

    uint64_t pushed = 0;
    uint32_t pushFailLogs = 0;
};

CRITICAL_SECTION g_bridgeCs;
bool g_bridgeCsInited = false;
Bridge* g_bridge = nullptr;
HANDLE g_ownerClaim = nullptr; // NODIX r139: this process's one bridge (shared_dx9_ipc.h)
bool g_fullscreenAsked = false; // (a swap chain was made windowed although the game asked for fullscreen)

DXGI_FORMAT SharedFormatFor(DXGI_FORMAT f)
{
    switch (f)
    {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        return DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:
        return f;
    }
}

void ApplyBorderless(HWND hwnd)
{
    if (hwnd == nullptr || !IsWindow(hwnd))
        return;
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi {};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi))
        return;
    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    style &= ~(WS_CAPTION | WS_THICKFRAME | WS_BORDER | WS_DLGFRAME | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX);
    style |= (WS_POPUP | WS_VISIBLE);
    SetWindowLongPtrW(hwnd, GWL_STYLE, style);
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    ex &= ~(WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_DLGMODALFRAME);
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex);
    SetWindowPos(hwnd, nullptr, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                 mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED | SWP_NOZORDER | SWP_NOACTIVATE);
    LogLine("Exclusive fullscreen asked: the game's window made borderless over its monitor instead");
}

void CloseShm(Bridge* b)
{
    if (b->shmBase != nullptr)
    {
        UnmapViewOfFile(b->shmBase);
        b->shmBase = nullptr;
    }
    if (b->hShmMap != nullptr)
    {
        CloseHandle(b->hShmMap);
        b->hShmMap = nullptr;
    }
}

void ReleaseSurfaces(Bridge* b)
{
    SafeRelease(b->shared10);
    SafeRelease(b->staging10);
    SafeRelease(b->shared);
    b->sharedHandle = nullptr;
    SafeRelease(b->staging);
    CloseShm(b);
}

bool CreateShm(Bridge* b)
{
    CloseShm(b);
    const uint64_t rowPitch = static_cast<uint64_t>(b->width) * 4ull;
    const uint64_t slotBytes = rowPitch * b->height;
    const uint64_t total = slotBytes * kNodixDx9RingSlots;
    if (total == 0 || total > 0x40000000ull)
        return false;
    const uint32_t gen = b->shmGen + 1u;
    wchar_t name[128] = {};
    NodixFormatShmName(GetCurrentProcessId(), gen, name, _countof(name));
    b->hShmMap = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, static_cast<DWORD>(total >> 32),
                                    static_cast<DWORD>(total & 0xFFFFFFFFu), name);
    if (b->hShmMap == nullptr)
        return false;
    b->shmBase = static_cast<BYTE*>(MapViewOfFile(b->hShmMap, FILE_MAP_WRITE, 0, 0, static_cast<SIZE_T>(total)));
    if (b->shmBase == nullptr)
    {
        CloseShm(b);
        return false;
    }
    b->shmGen = gen;
    b->ctrl->rowPitch = static_cast<uint32_t>(rowPitch);
    b->ctrl->slotBytes = static_cast<uint32_t>(slotBytes);
    b->ctrl->width = b->width;
    b->ctrl->height = b->height;
    b->ctrl->sharedTexHandle32 = 0;
    MemoryBarrier();
    b->ctrl->shmGeneration = gen;
    LogLine("Shared-memory ring %u (%ux%u)", gen, b->width, b->height);
    return true;
}

// The texture the host opens (or, after the host asked for it, the staging copy and the ring).
bool InitSurfaces(Bridge* b)
{
    ReleaseSurfaces(b);
    if (b->device == nullptr || b->width == 0 || b->height == 0)
        return false;

    b->sharedFormat = SharedFormatFor(b->bbFormat);
    D3D11_TEXTURE2D_DESC td {};
    td.Width = b->width;
    td.Height = b->height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = b->sharedFormat;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;

    if (!b->useShm)
    {
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
        HRESULT hr = b->device->CreateTexture2D(&td, nullptr, &b->shared);
        IDXGIResource* res = nullptr;
        if (SUCCEEDED(hr) && b->shared != nullptr && SUCCEEDED(b->shared->QueryInterface(IID_PPV_ARGS(&res))) &&
            res != nullptr)
        {
            res->GetSharedHandle(&b->sharedHandle);
            res->Release();
        }
        if (b->sharedHandle != nullptr && b->d10 != nullptr &&
            (FAILED(b->shared->QueryInterface(IID_PPV_ARGS(&b->shared10))) || b->shared10 == nullptr))
            b->sharedHandle = nullptr;
        if (b->sharedHandle != nullptr)
        {
            b->ctrl->width = b->width;
            b->ctrl->height = b->height;
            b->ctrl->rowPitch = b->width * 4u;
            b->ctrl->slotBytes = b->width * b->height * 4u;
            b->ctrl->sharedTexHandle32 = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(b->sharedHandle));
            MemoryBarrier();
            b->ctrl->shmGeneration = ++b->shmGen;
            LogLine("Shared texture for the host: %ux%u, format %u (back buffer %u), handle 0x%08X", b->width, b->height,
                    static_cast<unsigned>(b->sharedFormat), static_cast<unsigned>(b->bbFormat),
                    static_cast<unsigned>(reinterpret_cast<uintptr_t>(b->sharedHandle)));
            return true;
        }
        LogLine("WARN: no shared texture (hr=0x%08lX, format %u) - the shared-memory route instead", hr,
                static_cast<unsigned>(b->sharedFormat));
        SafeRelease(b->shared);
        b->useShm = true;
    }

    // The shared-memory route: 8-bit formats only (the host's ring is BGRA).
    if (b->sharedFormat != DXGI_FORMAT_R8G8B8A8_UNORM && b->sharedFormat != DXGI_FORMAT_B8G8R8A8_UNORM &&
        b->sharedFormat != DXGI_FORMAT_B8G8R8X8_UNORM)
    {
        LogLine("ERROR: back buffer format %u cannot go through the shared-memory ring", static_cast<unsigned>(b->bbFormat));
        return false;
    }
    b->swapRB = b->sharedFormat == DXGI_FORMAT_R8G8B8A8_UNORM;
    td.BindFlags = 0;
    td.MiscFlags = 0;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(b->device->CreateTexture2D(&td, nullptr, &b->staging)) || b->staging == nullptr)
        return false;
    if (b->d10 != nullptr && (FAILED(b->staging->QueryInterface(IID_PPV_ARGS(&b->staging10))) || b->staging10 == nullptr))
        return false;
    return CreateShm(b);
}

bool LaunchHost(Bridge* b)
{
    if (b->hostLaunched || g_moduleDir.empty())
        return false;
    std::wstring hostExe = g_moduleDir + L"\\NODIX\\NODIX_Host64.exe";
    if (GetFileAttributesW(hostExe.c_str()) == INVALID_FILE_ATTRIBUTES)
        hostExe = g_moduleDir + L"\\NODIX_Host64.exe";
    if (GetFileAttributesW(hostExe.c_str()) == INVALID_FILE_ATTRIBUTES)
    {
        LogLine("ERROR: NODIX_Host64.exe not found beside dxgi.dll or in NODIX\\");
        return false;
    }
    wchar_t cmd[512] = {};
    _snwprintf_s(cmd, _countof(cmd), _TRUNCATE, L"\"%ls\" --pid %lu", hostExe.c_str(),
                 static_cast<unsigned long>(GetCurrentProcessId()));
    STARTUPINFOW si {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi {};
    if (!CreateProcessW(hostExe.c_str(), cmd, nullptr, nullptr, FALSE, 0, nullptr, g_moduleDir.c_str(), &si, &pi))
    {
        LogLine("ERROR: CreateProcessW(%ls) failed (err=%lu)", hostExe.c_str(), GetLastError());
        return false;
    }
    CloseHandle(pi.hThread);
    b->hHostProcess = pi.hProcess;
    b->hostLaunched = true;
    if (b->ctrl != nullptr)
        b->ctrl->hostPid = pi.dwProcessId;
    LogLine("Launched NODIX_Host64.exe (pid %lu)", static_cast<unsigned long>(pi.dwProcessId));
    return true;
}

void ShutdownBridge(Bridge* b)
{
    if (b == nullptr)
        return;
    NodixReleaseBridgeOwner(g_ownerClaim); // NODIX r139
    if (b->ctrl != nullptr)
    {
        InterlockedExchange(&b->ctrl->shutdownRequested, 1);
        InterlockedExchange(&b->ctrl->hostReady, 0);
    }
    if (b->hEvt != nullptr)
        SetEvent(b->hEvt);
    ReleaseSurfaces(b);
    SafeRelease(b->d10);
    SafeRelease(b->context);
    SafeRelease(b->device);
    if (b->hHostProcess != nullptr)
    {
        WaitForSingleObject(b->hHostProcess, 2000);
        CloseHandle(b->hHostProcess);
    }
    if (b->ctrl != nullptr)
        UnmapViewOfFile(b->ctrl);
    if (b->hCtrlMap != nullptr)
        CloseHandle(b->hCtrlMap);
    if (b->hEvt != nullptr)
        CloseHandle(b->hEvt);
    LogLine("Bridge shut down after %llu frames", b->pushed);
    delete b;
}

bool HostActive(Bridge* b)
{
    if (b->ctrl == nullptr || b->hHostProcess == nullptr)
        return false;
    if (WaitForSingleObject(b->hHostProcess, 0) != WAIT_TIMEOUT)
        return false;
    return InterlockedCompareExchange(&b->ctrl->hostReady, 0, 0) != 0;
}

// The game waits while the host has not taken the frame before (at most 100 ms): it then makes only the frames the
// host uses. Without it an old game runs at thousands of frames a second (its own Present waits for nothing here),
// and that load on the card starved DLSS 5 and frame generation (5 real fps, none generated, in tools\dx_test).
void WaitForHost(Bridge* b)
{
    static HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    const ULONGLONG start = GetTickCount64();
    while (InterlockedCompareExchange64(&b->ctrl->producedSeq, 0, 0) > InterlockedCompareExchange64(&b->ctrl->consumedSeq, 0, 0))
    {
        if (GetTickCount64() - start > 100 || !HostActive(b))
            return;
        if (timer != nullptr)
        {
            LARGE_INTEGER due {};
            due.QuadPart = -2500; // 0.25 ms
            SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
            WaitForSingleObject(timer, 5);
        }
        else
        {
            SwitchToThread();
        }
    }
}

// The game's main swap chain: a visible top-level window of a usable size.
bool Eligible(IDXGISwapChain* sc, DXGI_SWAP_CHAIN_DESC& desc)
{
    if (FAILED(sc->GetDesc(&desc)) || desc.OutputWindow == nullptr || !IsWindow(desc.OutputWindow))
        return false;
    if (GetAncestor(desc.OutputWindow, GA_ROOT) != desc.OutputWindow)
        return false;
    return desc.BufferDesc.Width >= 320 && desc.BufferDesc.Height >= 240;
}

void WatchSwapChainLifetime(IDXGISwapChain* sc); // NODIX r139 (below)

Bridge* SetupBridge(IDXGISwapChain* sc, const DXGI_SWAP_CHAIN_DESC& desc)
{
    auto* b = new Bridge();
    b->sc = sc;
    b->hwnd = desc.OutputWindow;
    b->width = desc.BufferDesc.Width;
    b->height = desc.BufferDesc.Height;
    b->bbFormat = desc.BufferDesc.Format;

    if (FAILED(sc->GetDevice(IID_PPV_ARGS(&b->device))) || b->device == nullptr)
    {
        LogLine("ERROR: the swap chain's device does not answer as a DX11 device - not bridged");
        delete b;
        return nullptr;
    }
    b->device->GetImmediateContext(&b->context);
    {
        const bool isDx10 = SUCCEEDED(sc->GetDevice(IID_PPV_ARGS(&b->d10))) && b->d10 != nullptr;
        LogLine("Game swap chain: %ux%u, format %u, %u buffers, swap effect %u, %s device, feature level %X",
                b->width, b->height, static_cast<unsigned>(b->bbFormat), desc.BufferCount,
                static_cast<unsigned>(desc.SwapEffect), isDx10 ? "DX10" : "DX11",
                static_cast<unsigned>(b->device->GetFeatureLevel()));
    }

    const DWORD pid = GetCurrentProcessId();
    wchar_t ctrlName[128] = {}, evtName[128] = {};
    NodixFormatCtrlName(pid, ctrlName, _countof(ctrlName));
    NodixFormatEventName(pid, evtName, _countof(evtName));
    b->hEvt = CreateEventW(nullptr, FALSE, FALSE, evtName);
    b->hCtrlMap = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(NodixDx9Ctrl), ctrlName);
    b->ctrl = b->hCtrlMap != nullptr ? static_cast<NodixDx9Ctrl*>(MapViewOfFile(b->hCtrlMap, FILE_MAP_ALL_ACCESS, 0, 0,
                                                                                 sizeof(NodixDx9Ctrl)))
                                     : nullptr;
    if (b->hEvt == nullptr || b->ctrl == nullptr)
    {
        LogLine("ERROR: IPC objects could not be made (err=%lu)", GetLastError());
        ShutdownBridge(b);
        return nullptr;
    }
    std::memset(b->ctrl, 0, sizeof(NodixDx9Ctrl));
    b->ctrl->magic = kNodixDx9IpcMagic;
    b->ctrl->version = kNodixDx9IpcVersion;
    b->ctrl->gamePid = pid;
    b->ctrl->gameHwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(b->hwnd));
    b->ctrl->presentationInterval = 1;
    b->ctrl->isEx = 1;
    b->gameWantsFullscreen = g_fullscreenAsked;
    b->ctrl->isFullscreen = (!desc.Windowed || b->gameWantsFullscreen) ? 1u : 0u;
    wcsncpy_s(b->ctrl->gameExe, _countof(b->ctrl->gameExe), g_gameExeName.c_str(), _TRUNCATE);

    if (!InitSurfaces(b))
    {
        ShutdownBridge(b);
        return nullptr;
    }
    LaunchHost(b);
    return b;
}

void CopyRowsToRing(Bridge* b, const BYTE* src, UINT srcPitch, LONGLONG seq)
{
    BYTE* dst = b->shmBase + static_cast<size_t>(seq % kNodixDx9RingSlots) * b->ctrl->slotBytes;
    const UINT rowBytes = b->width * 4u;
    for (UINT y = 0; y < b->height; ++y)
    {
        const BYTE* s = src + static_cast<size_t>(y) * srcPitch;
        BYTE* d = dst + static_cast<size_t>(y) * b->ctrl->rowPitch;
        if (!b->swapRB)
        {
            std::memcpy(d, s, rowBytes);
            continue;
        }
        const uint32_t* s32 = reinterpret_cast<const uint32_t*>(s);
        uint32_t* d32 = reinterpret_cast<uint32_t*>(d);
        for (UINT x = 0; x < b->width; ++x)
        {
            const uint32_t v = s32[x];
            d32[x] = (v & 0xFF00FF00u) | ((v & 0x00FF0000u) >> 16) | ((v & 0x000000FFu) << 16);
        }
    }
}

// A DX10 game's frame, through its DX10 device.
void PushFrame10(Bridge* b)
{
    ID3D10Texture2D* bb = nullptr;
    if (FAILED(b->sc->GetBuffer(0, IID_PPV_ARGS(&bb))) || bb == nullptr)
    {
        if (b->pushFailLogs++ < 5)
            LogLine("WARN: GetBuffer(0) as a DX10 texture failed");
        return;
    }
    D3D10_TEXTURE2D_DESC bd {};
    bb->GetDesc(&bd);
    ID3D10Texture2D* target = b->useShm ? b->staging10 : b->shared10;
    if (target == nullptr || (bd.SampleDesc.Count > 1 && b->useShm))
    {
        bb->Release();
        return;
    }
    if (bd.SampleDesc.Count > 1)
        b->d10->ResolveSubresource(target, 0, bb, 0, b->sharedFormat);
    else
        b->d10->CopyResource(target, bb);
    bb->Release();

    LONGLONG seq = 0;
    if (!b->useShm)
    {
        b->d10->Flush();
        seq = InterlockedIncrement64(&b->ctrl->producedSeq);
    }
    else
    {
        D3D10_MAPPED_TEXTURE2D map {};
        if (FAILED(b->staging10->Map(0, D3D10_MAP_READ, 0, &map)) || map.pData == nullptr)
            return;
        seq = b->ctrl->producedSeq + 1;
        CopyRowsToRing(b, static_cast<const BYTE*>(map.pData), map.RowPitch, seq);
        b->staging10->Unmap(0);
        MemoryBarrier();
        InterlockedExchange64(&b->ctrl->producedSeq, seq);
    }
    if (b->hEvt != nullptr)
        SetEvent(b->hEvt);
    if (++b->pushed == 1)
        LogLine("First frame to the host (seq %lld, %s, through the DX10 device)", seq,
                b->useShm ? "shared memory" : "shared texture");
}

void PushFrame(Bridge* b, UINT syncInterval)
{
    if (b->failed || !HostActive(b))
        return;
    b->ctrl->presentationInterval = syncInterval;
    WaitForHost(b);

    static const bool forceShm = GetEnvironmentVariableW(L"NODIX_DXGI_SHM", nullptr, 0) > 0; // (tests only)
    if (!b->useShm && (forceShm || InterlockedCompareExchange(&b->ctrl->fallbackToShm, 0, 0) != 0))
    {
        LogLine("The host could not open the shared texture: the shared-memory route instead");
        b->useShm = true;
        if (!InitSurfaces(b))
        {
            b->failed = true;
            return;
        }
    }

    if (b->d10 != nullptr)
    {
        PushFrame10(b);
        return;
    }

    ID3D11Texture2D* bb = nullptr;
    if (FAILED(b->sc->GetBuffer(0, IID_PPV_ARGS(&bb))) || bb == nullptr)
    {
        if (b->pushFailLogs++ < 5)
            LogLine("WARN: GetBuffer(0) failed");
        return;
    }
    D3D11_TEXTURE2D_DESC bd {};
    bb->GetDesc(&bd);
    ID3D11Texture2D* target = b->useShm ? b->staging : b->shared;
    if (target == nullptr)
    {
        bb->Release();
        return;
    }
    if (bd.SampleDesc.Count > 1)
    {
        if (b->useShm)
        {
            if (b->pushFailLogs++ < 5)
                LogLine("WARN: a multisampled back buffer cannot go through the shared-memory route");
            bb->Release();
            return;
        }
        b->context->ResolveSubresource(target, 0, bb, 0, b->sharedFormat);
    }
    else
    {
        b->context->CopyResource(target, bb);
    }
    bb->Release();

    LONGLONG seq = 0;
    if (!b->useShm)
    {
        b->context->Flush();
        seq = InterlockedIncrement64(&b->ctrl->producedSeq);
    }
    else
    {
        D3D11_MAPPED_SUBRESOURCE map {};
        if (FAILED(b->context->Map(b->staging, 0, D3D11_MAP_READ, 0, &map)) || map.pData == nullptr)
            return;
        seq = b->ctrl->producedSeq + 1;
        CopyRowsToRing(b, static_cast<const BYTE*>(map.pData), map.RowPitch, seq);
        b->context->Unmap(b->staging, 0);
        MemoryBarrier();
        InterlockedExchange64(&b->ctrl->producedSeq, seq);
    }
    if (b->hEvt != nullptr)
        SetEvent(b->hEvt);
    if (++b->pushed == 1)
        LogLine("First frame to the host (seq %lld, %s)", seq, b->useShm ? "shared memory" : "shared texture");
}

// Before the game's Present: this swap chain bridged (the first eligible one), its frame pushed.
void OnPresent(IDXGISwapChain* sc, UINT syncInterval, UINT flags)
{
    if ((flags & DXGI_PRESENT_TEST) != 0 || !g_bridgeCsInited)
        return;
    EnterCriticalSection(&g_bridgeCs);
    if (g_bridge == nullptr)
    {
        DXGI_SWAP_CHAIN_DESC desc {};
        static IDXGISwapChain* refused = nullptr;
        // NODIX r139: not while the DX9 proxy bridges this game (it is asked again at the next Present)
        static bool toldOther = false;
        if (sc != refused && Eligible(sc, desc))
        {
            if (g_ownerClaim == nullptr)
                g_ownerClaim = NodixClaimBridgeOwner();
            if (g_ownerClaim == nullptr)
            {
                if (!toldOther)
                {
                    toldOther = true;
                    LogLine("The DX9 proxy already bridges this game - this DXGI swap chain is left as it is");
                }
            }
            else
            {
                toldOther = false;
                g_bridge = SetupBridge(sc, desc);
                if (g_bridge == nullptr)
                {
                    refused = sc;
                    NodixReleaseBridgeOwner(g_ownerClaim);
                }
                else
                    WatchSwapChainLifetime(sc); // NODIX r139
            }
        }
    }
    if (g_bridge != nullptr && g_bridge->sc == sc)
        PushFrame(g_bridge, syncInterval);
    LeaveCriticalSection(&g_bridgeCs);
}

// The game's own Present still runs (under the host's window), without waiting for the screen: the host paces.
// NODIX r139: a call that comes back into the same hook again and again on one thread is a loop between hooks - ours
// and overlays' (Steam's and Epic's in Tomb Raider 2013) calling each other until the stack overflows. From the third
// level on it ends here, and the hook is named once in the log.
// r139b: at the third level dxgi's own function (read from dxgi.dll's file, vtable_clean.h) is called once, so the work
// the game asked for is done exactly one time and every hook on the way back returns normally. Should that come back
// too (an inline hook on dxgi's own code), the level after it ends with success (each hook says what that means).
thread_local int t_hookDepth[4] = {};
enum HookSlot { kSlotPresent, kSlotResize, kSlotSetFs, kSlotGetFs };
struct HookDepth
{
    explicit HookDepth(HookSlot s) : slot(s) { ++t_hookDepth[slot]; }
    ~HookDepth() { --t_hookDepth[slot]; }
    bool Looping(const char* name, bool haveClean) const
    {
        if (t_hookDepth[slot] < 3)
            return false;
        static LONG told[4] = {};
        if (InterlockedExchange(&told[slot], 1) == 0)
            LogLine("WARN: %s came back into itself %d deep on one thread - a loop between hooks (an overlay's and "
                    "ours); %s", name, t_hookDepth[slot],
                    haveClean ? "dxgi's own function is called once here, the loop ends" : "it is ended here");
        return true;
    }
    // the level where dxgi's own function is called (deeper than that: success)
    bool CallClean(const void* fn) const { return fn != nullptr && t_hookDepth[slot] == 3; }
    HookSlot slot;
};

HRESULT STDMETHODCALLTYPE hkPresent(IDXGISwapChain* sc, UINT syncInterval, UINT flags)
{
    HookDepth depth(kSlotPresent);
    if (depth.Looping("Present", c_Present != nullptr)) // (S_OK: the host shows the game's frames anyway)
        return depth.CallClean(c_Present) ? c_Present(sc, syncInterval, flags) : S_OK;
    if (t_inPresent > 0)
        return o_Present(sc, syncInterval, flags);
    ++t_inPresent;
    OnPresent(sc, syncInterval, flags);
    const bool bridged = g_bridge != nullptr && g_bridge->sc == sc;
    const HRESULT hr = o_Present(sc, bridged && (flags & DXGI_PRESENT_TEST) == 0 ? 0 : syncInterval, flags);
    --t_inPresent;
    return hr;
}

HRESULT STDMETHODCALLTYPE hkPresent1(IDXGISwapChain1* sc, UINT syncInterval, UINT flags,
                                     const DXGI_PRESENT_PARAMETERS* params)
{
    HookDepth depth(kSlotPresent);
    if (depth.Looping("Present1", c_Present1 != nullptr))
        return depth.CallClean(c_Present1) ? c_Present1(sc, syncInterval, flags, params) : S_OK;
    if (t_inPresent > 0)
        return o_Present1(sc, syncInterval, flags, params);
    ++t_inPresent;
    OnPresent(sc, syncInterval, flags);
    const bool bridged = g_bridge != nullptr && g_bridge->sc == sc;
    const HRESULT hr = o_Present1(sc, bridged && (flags & DXGI_PRESENT_TEST) == 0 ? 0 : syncInterval, flags, params);
    --t_inPresent;
    return hr;
}

HRESULT STDMETHODCALLTYPE hkResizeBuffers(IDXGISwapChain* sc, UINT count, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags)
{
    HookDepth depth(kSlotResize);
    if (depth.Looping("ResizeBuffers", c_ResizeBuffers != nullptr)) // (the outer call does the bridge's part)
        return depth.CallClean(c_ResizeBuffers) ? c_ResizeBuffers(sc, count, w, h, fmt, flags) : S_OK;
    const HRESULT hr = o_ResizeBuffers(sc, count, w, h, fmt, flags);
    if (SUCCEEDED(hr) && g_bridgeCsInited)
    {
        EnterCriticalSection(&g_bridgeCs);
        if (g_bridge != nullptr && g_bridge->sc == sc)
        {
            DXGI_SWAP_CHAIN_DESC desc {};
            if (SUCCEEDED(sc->GetDesc(&desc)))
            {
                g_bridge->width = desc.BufferDesc.Width;
                g_bridge->height = desc.BufferDesc.Height;
                g_bridge->bbFormat = desc.BufferDesc.Format;
                LogLine("ResizeBuffers: %ux%u, format %u", g_bridge->width, g_bridge->height,
                        static_cast<unsigned>(g_bridge->bbFormat));
                if (!InitSurfaces(g_bridge))
                    g_bridge->failed = true;
                if (g_bridge->hEvt != nullptr)
                    SetEvent(g_bridge->hEvt);
            }
        }
        LeaveCriticalSection(&g_bridgeCs);
    }
    return hr;
}

// Exclusive fullscreen would put the game above the host's window: the game is told it got it, and its window
// covers the monitor instead.
HRESULT STDMETHODCALLTYPE hkSetFullscreenState(IDXGISwapChain* sc, BOOL fullscreen, IDXGIOutput* target)
{
    HookDepth depth(kSlotSetFs);
    if (depth.Looping("SetFullscreenState", c_SetFullscreenState != nullptr)) // (S_OK: the game is kept windowed)
        return depth.CallClean(c_SetFullscreenState) ? c_SetFullscreenState(sc, fullscreen, target) : S_OK;
    DXGI_SWAP_CHAIN_DESC desc {};
    if (fullscreen && SUCCEEDED(sc->GetDesc(&desc)))
    {
        EnterCriticalSection(&g_bridgeCs);
        if (g_bridge != nullptr && g_bridge->sc == sc)
        {
            g_bridge->gameWantsFullscreen = true;
            g_bridge->ctrl->isFullscreen = 1;
        }
        LeaveCriticalSection(&g_bridgeCs);
        ApplyBorderless(desc.OutputWindow);
        return S_OK;
    }
    EnterCriticalSection(&g_bridgeCs);
    if (g_bridge != nullptr && g_bridge->sc == sc)
        g_bridge->gameWantsFullscreen = false;
    LeaveCriticalSection(&g_bridgeCs);
    return o_SetFullscreenState(sc, fullscreen, target);
}

HRESULT STDMETHODCALLTYPE hkGetFullscreenState(IDXGISwapChain* sc, BOOL* fullscreen, IDXGIOutput** target)
{
    HookDepth depth(kSlotGetFs);
    if (depth.Looping("GetFullscreenState", c_GetFullscreenState != nullptr))
    {
        if (depth.CallClean(c_GetFullscreenState))
            return c_GetFullscreenState(sc, fullscreen, target);
        if (fullscreen != nullptr)
            *fullscreen = FALSE;
        if (target != nullptr)
            *target = nullptr;
        return S_OK;
    }
    const HRESULT hr = o_GetFullscreenState(sc, fullscreen, target);
    if (SUCCEEDED(hr) && fullscreen != nullptr && g_bridge != nullptr && g_bridge->sc == sc && g_bridge->gameWantsFullscreen)
        *fullscreen = TRUE;
    return hr;
}

// NODIX r139: the end of the bridged swap chain, without a hook on its Release. (Our bridge holds no reference to the
// swap chain: when the game's last one goes, the bridge goes with it.) r138 patched IDXGISwapChain::Release in the
// vtable; with Steam's and Epic's overlays in the game (Tomb Raider 2013) the three Release hooks called each other
// for ever and the game died of a stack overflow at Play. Now a small object is handed to the swap chain as private data
// (SetPrivateDataInterface): DXGI holds it and lets it go when the swap chain itself is destroyed - that is the signal.
void OnBridgedSwapChainGone(IDXGISwapChain* sc)
{
    if (!g_bridgeCsInited)
        return;
    EnterCriticalSection(&g_bridgeCs);
    if (g_bridge != nullptr && g_bridge->sc == sc)
    {
        Bridge* b = g_bridge;
        g_bridge = nullptr;
        ShutdownBridge(b);
        LogLine("The game's swap chain was destroyed: bridge shut down");
    }
    LeaveCriticalSection(&g_bridgeCs);
}

struct SwapChainLifetime final : IUnknown
{
    explicit SwapChainLifetime(IDXGISwapChain* s) : sc(s) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** pp) override
    {
        if (pp == nullptr)
            return E_POINTER;
        if (riid == __uuidof(IUnknown))
        {
            *pp = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        *pp = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&refs)); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const LONG left = InterlockedDecrement(&refs);
        if (left == 0)
        {
            OnBridgedSwapChainGone(sc);
            delete this;
        }
        return static_cast<ULONG>(left);
    }
    LONG refs = 1;
    IDXGISwapChain* sc;
};

// {6E0D1A39-2F4B-4C8E-9A51-3C7E1B228D40}
const GUID kNodixLifetimeGuid = { 0x6e0d1a39, 0x2f4b, 0x4c8e, { 0x9a, 0x51, 0x3c, 0x7e, 0x1b, 0x22, 0x8d, 0x40 } };

void WatchSwapChainLifetime(IDXGISwapChain* sc)
{
    auto* watch = new SwapChainLifetime(sc);
    if (FAILED(sc->SetPrivateDataInterface(kNodixLifetimeGuid, watch)))
        LogLine("WARN: the swap chain took no private data - its end will not be seen (the bridge ends with the game)");
    watch->Release(); // (the swap chain holds it now, or nothing does and it is gone)
}

void HookSwapChain(IUnknown* scUnknown)
{
    IDXGISwapChain* sc = nullptr;
    if (scUnknown == nullptr || FAILED(scUnknown->QueryInterface(IID_PPV_ARGS(&sc))) || sc == nullptr)
        return;
    // NODIX r139b: the loop breaker's targets, from dxgi.dll's file (whatever is in the vtable now)
    if (c_Present == nullptr)
    {
        c_Present = reinterpret_cast<PFN_Present>(NodixCleanVtableEntry(sc, 8, L"dxgi.dll", g_self));
        c_SetFullscreenState = reinterpret_cast<PFN_SetFullscreenState>(NodixCleanVtableEntry(sc, 10, L"dxgi.dll", g_self));
        c_GetFullscreenState = reinterpret_cast<PFN_GetFullscreenState>(NodixCleanVtableEntry(sc, 11, L"dxgi.dll", g_self));
        c_ResizeBuffers = reinterpret_cast<PFN_ResizeBuffers>(NodixCleanVtableEntry(sc, 13, L"dxgi.dll", g_self));
        void** vt = *reinterpret_cast<void***>(sc);
        LogLine("dxgi's own Present=0x%p (vtable now 0x%p), ResizeBuffers=0x%p (now 0x%p)%s",
                reinterpret_cast<void*>(c_Present), vt[8], reinterpret_cast<void*>(c_ResizeBuffers), vt[13],
                c_Present == nullptr ? " - not readable, hook loops end with success" : "");
    }
    bool ok = PatchVtableSlot(sc, 8, reinterpret_cast<void*>(&hkPresent), reinterpret_cast<void**>(&o_Present));
    ok = PatchVtableSlot(sc, 13, reinterpret_cast<void*>(&hkResizeBuffers), reinterpret_cast<void**>(&o_ResizeBuffers)) && ok;
    ok = PatchVtableSlot(sc, 10, reinterpret_cast<void*>(&hkSetFullscreenState),
                         reinterpret_cast<void**>(&o_SetFullscreenState)) && ok;
    ok = PatchVtableSlot(sc, 11, reinterpret_cast<void*>(&hkGetFullscreenState),
                         reinterpret_cast<void**>(&o_GetFullscreenState)) && ok;
    // (NODIX r139: Release is no longer patched - see WatchSwapChainLifetime)
    IDXGISwapChain1* sc1 = nullptr;
    if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc1))) && sc1 != nullptr)
    {
        if (c_Present1 == nullptr)
            c_Present1 = reinterpret_cast<PFN_Present1>(NodixCleanVtableEntry(sc1, 22, L"dxgi.dll", g_self));
        PatchVtableSlot(sc1, 22, reinterpret_cast<void*>(&hkPresent1), reinterpret_cast<void**>(&o_Present1));
        sc1->Release();
    }
    sc->Release();
    static bool told = false;
    if (!told)
    {
        told = true;
        LogLine(ok ? "Swap chain hooks installed" : "WARN: some swap chain hooks could not be installed");
    }
}

// A swap chain asked for exclusive fullscreen at creation: made windowed, its window borderless.
void KeepWindowed(BOOL& windowed, HWND hwnd)
{
    if (windowed)
        return;
    windowed = TRUE;
    ApplyBorderless(hwnd);
}

HRESULT STDMETHODCALLTYPE hkCreateSwapChain(IDXGIFactory* f, IUnknown* device, DXGI_SWAP_CHAIN_DESC* desc,
                                            IDXGISwapChain** out)
{
    DXGI_SWAP_CHAIN_DESC local {};
    DXGI_SWAP_CHAIN_DESC* use = desc;
    bool wanted = false;
    if (desc != nullptr)
    {
        local = *desc;
        wanted = !local.Windowed;
        KeepWindowed(local.Windowed, local.OutputWindow);
        local.BufferDesc.RefreshRate = {};
        use = &local;
    }
    const HRESULT hr = o_CreateSwapChain(f, device, use, out);
    LogLine("CreateSwapChain %ux%u format %u windowed %d (asked %d): 0x%08lX", local.BufferDesc.Width,
            local.BufferDesc.Height, static_cast<unsigned>(local.BufferDesc.Format), local.Windowed ? 1 : 0,
            wanted ? 0 : 1, hr);
    if (SUCCEEDED(hr) && out != nullptr && *out != nullptr)
    {
        HookSwapChain(*out);
        if (wanted)
            g_fullscreenAsked = true; // (the bridge starts at the first Present and tells the host)
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hkCreateSwapChainForHwnd(IDXGIFactory2* f, IUnknown* device, HWND hwnd,
                                                   const DXGI_SWAP_CHAIN_DESC1* desc,
                                                   const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fsDesc, IDXGIOutput* output,
                                                   IDXGISwapChain1** out)
{
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC fs {};
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* useFs = fsDesc;
    if (fsDesc != nullptr && !fsDesc->Windowed)
    {
        fs = *fsDesc;
        KeepWindowed(fs.Windowed, hwnd);
        useFs = &fs;
    }
    const HRESULT hr = o_CreateSwapChainForHwnd(f, device, hwnd, desc, useFs, output, out);
    LogLine("CreateSwapChainForHwnd %ux%u format %u: 0x%08lX", desc ? desc->Width : 0, desc ? desc->Height : 0,
            desc ? static_cast<unsigned>(desc->Format) : 0, hr);
    if (SUCCEEDED(hr) && out != nullptr && *out != nullptr)
        HookSwapChain(*out);
    return hr;
}

void HookFactory(void* pp, REFIID riid)
{
    if (pp == nullptr)
        return;
    IUnknown* unk = static_cast<IUnknown*>(pp);
    IDXGIFactory* f = nullptr;
    if (SUCCEEDED(unk->QueryInterface(IID_PPV_ARGS(&f))) && f != nullptr)
    {
        PatchVtableSlot(f, 10, reinterpret_cast<void*>(&hkCreateSwapChain), reinterpret_cast<void**>(&o_CreateSwapChain));
        f->Release();
    }
    IDXGIFactory2* f2 = nullptr;
    if (SUCCEEDED(unk->QueryInterface(IID_PPV_ARGS(&f2))) && f2 != nullptr)
    {
        PatchVtableSlot(f2, 15, reinterpret_cast<void*>(&hkCreateSwapChainForHwnd),
                        reinterpret_cast<void**>(&o_CreateSwapChainForHwnd));
        f2->Release();
    }
    (void) riid;
}
} // namespace

// ---------------------------------------------------------------------------------------------------------------
// The factory exports: Windows' factory, with its swap chain creation hooked
// ---------------------------------------------------------------------------------------------------------------
extern "C" HRESULT WINAPI Proxy_CreateDXGIFactory(REFIID riid, void** pp)
{
    EnsureRealDxgi();
    auto fn = reinterpret_cast<HRESULT(WINAPI*)(REFIID, void**)>(g_fn[11]);
    if (fn == nullptr)
        return E_FAIL;
    const HRESULT hr = fn(riid, pp);
    if (SUCCEEDED(hr) && pp != nullptr)
        HookFactory(*pp, riid);
    return hr;
}

extern "C" HRESULT WINAPI Proxy_CreateDXGIFactory1(REFIID riid, void** pp)
{
    EnsureRealDxgi();
    auto fn = reinterpret_cast<HRESULT(WINAPI*)(REFIID, void**)>(g_fn[9]);
    if (fn == nullptr)
        return E_FAIL;
    const HRESULT hr = fn(riid, pp);
    if (SUCCEEDED(hr) && pp != nullptr)
        HookFactory(*pp, riid);
    return hr;
}

extern "C" HRESULT WINAPI Proxy_CreateDXGIFactory2(UINT flags, REFIID riid, void** pp)
{
    EnsureRealDxgi();
    auto fn = reinterpret_cast<HRESULT(WINAPI*)(UINT, REFIID, void**)>(g_fn[10]);
    if (fn == nullptr)
        return E_FAIL;
    const HRESULT hr = fn(flags, riid, pp);
    if (SUCCEEDED(hr) && pp != nullptr)
        HookFactory(*pp, riid);
    return hr;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        g_self = hModule;
        DisableThreadLibraryCalls(hModule);
        InitPaths(hModule);
        InitializeCriticalSection(&g_logCs);
        g_logCsInited = true;
        InitializeCriticalSection(&g_bridgeCs);
        g_bridgeCsInited = true;
        LogLine("NODIX dxgi_x86 (r139) loaded into %ls", g_gameExeName.c_str());
    }
    return TRUE;
}
