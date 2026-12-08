#include "pch.h"
#include "D3D9_Hooks.h"

#include <Config.h>
#include <State.h>
#include <Util.h>

#include <detours/detours.h>
#include <hooks/Hook_Utils.h>
#include <misc/HiddenWindow.h>
#include <proxies/KernelBase_Proxy.h>
#include <with_dx12/dx9_with_dx12.h>
#include <with_dx12/dx9_depth.h>

#include <d3d9.h>
#include <unordered_map>

namespace
{
using PFN_Direct3DCreate9 = IDirect3D9*(WINAPI*)(UINT SDKVersion);
using PFN_Direct3DCreate9Ex = HRESULT(WINAPI*)(UINT SDKVersion, IDirect3D9Ex** ppD3D);
using PFN_CreateDevice = HRESULT(WINAPI*)(IDirect3D9* This, UINT Adapter, D3DDEVTYPE DeviceType, HWND hFocusWindow,
                                           DWORD BehaviorFlags, D3DPRESENT_PARAMETERS* pPresentationParameters,
                                           IDirect3DDevice9** ppReturnedDeviceInterface);
using PFN_CreateDeviceEx = HRESULT(WINAPI*)(IDirect3D9Ex* This, UINT Adapter, D3DDEVTYPE DeviceType, HWND hFocusWindow,
                                             DWORD BehaviorFlags, D3DPRESENT_PARAMETERS* pPresentationParameters,
                                             D3DDISPLAYMODEEX* pFullscreenDisplayMode,
                                             IDirect3DDevice9Ex** ppReturnedDeviceInterface);
using PFN_DeviceRelease = ULONG(WINAPI*)(IDirect3DDevice9* This);
using PFN_Reset = HRESULT(WINAPI*)(IDirect3DDevice9* This, D3DPRESENT_PARAMETERS* pPresentationParameters);
using PFN_Present = HRESULT(WINAPI*)(IDirect3DDevice9* This, CONST RECT* pSourceRect, CONST RECT* pDestRect,
                                     HWND hDestWindowOverride, CONST RGNDATA* pDirtyRegion);
using PFN_PresentEx = HRESULT(WINAPI*)(IDirect3DDevice9Ex* This, CONST RECT* pSourceRect, CONST RECT* pDestRect,
                                       HWND hDestWindowOverride, CONST RGNDATA* pDirtyRegion, DWORD dwFlags);
using PFN_ResetEx = HRESULT(WINAPI*)(IDirect3DDevice9Ex* This, D3DPRESENT_PARAMETERS* pPresentationParameters,
                                     D3DDISPLAYMODEEX* pFullscreenDisplayMode);
using PFN_SwapChainPresent = HRESULT(WINAPI*)(IDirect3DSwapChain9* This, CONST RECT* pSourceRect,
                                              CONST RECT* pDestRect, HWND hDestWindowOverride,
                                              CONST RGNDATA* pDirtyRegion, DWORD dwFlags);
// NODIX r136: the game's depth (with_dx12/dx9_depth.h)
using PFN_CreateTexture = HRESULT(WINAPI*)(IDirect3DDevice9* This, UINT Width, UINT Height, UINT Levels, DWORD Usage,
                                           D3DFORMAT Format, D3DPOOL Pool, IDirect3DTexture9** ppTexture,
                                           HANDLE* pSharedHandle);
using PFN_CreateDepthStencilSurface = HRESULT(WINAPI*)(IDirect3DDevice9* This, UINT Width, UINT Height,
                                                       D3DFORMAT Format, D3DMULTISAMPLE_TYPE MultiSample,
                                                       DWORD MultisampleQuality, BOOL Discard,
                                                       IDirect3DSurface9** ppSurface, HANDLE* pSharedHandle);
using PFN_SetDepthStencilSurface = HRESULT(WINAPI*)(IDirect3DDevice9* This, IDirect3DSurface9* pNewZStencil);
using PFN_Clear = HRESULT(WINAPI*)(IDirect3DDevice9* This, DWORD Count, CONST D3DRECT* pRects, DWORD Flags,
                                   D3DCOLOR Color, float Z, DWORD Stencil);
using PFN_DrawPrimitive = HRESULT(WINAPI*)(IDirect3DDevice9* This, D3DPRIMITIVETYPE PrimitiveType, UINT StartVertex,
                                           UINT PrimitiveCount);
using PFN_DrawIndexedPrimitive = HRESULT(WINAPI*)(IDirect3DDevice9* This, D3DPRIMITIVETYPE PrimitiveType,
                                                  INT BaseVertexIndex, UINT MinVertexIndex, UINT NumVertices,
                                                  UINT startIndex, UINT primCount);
using PFN_DrawPrimitiveUP = HRESULT(WINAPI*)(IDirect3DDevice9* This, D3DPRIMITIVETYPE PrimitiveType,
                                             UINT PrimitiveCount, CONST void* pVertexStreamZeroData,
                                             UINT VertexStreamZeroStride);
using PFN_DrawIndexedPrimitiveUP = HRESULT(WINAPI*)(IDirect3DDevice9* This, D3DPRIMITIVETYPE PrimitiveType,
                                                    UINT MinVertexIndex, UINT NumVertices, UINT PrimitiveCount,
                                                    CONST void* pIndexData, D3DFORMAT IndexDataFormat,
                                                    CONST void* pVertexStreamZeroData, UINT VertexStreamZeroStride);

HMODULE g_d3d9OriginalModule = nullptr;
std::mutex g_hookMutex;
bool g_d3d9CreateHooked = false;
bool g_d3d9InterfaceHooked = false;
bool g_d3d9ExInterfaceHooked = false;
bool g_deviceHooksInstalled = false;
bool g_deviceExHooksInstalled = false;
bool g_swapchainHookInstalled = false;

PFN_Direct3DCreate9 o_Direct3DCreate9 = nullptr;
PFN_Direct3DCreate9Ex o_Direct3DCreate9Ex = nullptr;
PFN_CreateDevice o_CreateDevice = nullptr;
PFN_CreateDeviceEx o_CreateDeviceEx = nullptr;
PFN_DeviceRelease o_DeviceRelease = nullptr;
PFN_Reset o_Reset = nullptr;
PFN_Present o_Present = nullptr;
PFN_PresentEx o_PresentEx = nullptr;
PFN_ResetEx o_ResetEx = nullptr;
PFN_SwapChainPresent o_SwapChainPresent = nullptr;
PFN_CreateTexture o_CreateTexture = nullptr;
PFN_CreateDepthStencilSurface o_CreateDepthStencilSurface = nullptr;
PFN_SetDepthStencilSurface o_SetDepthStencilSurface = nullptr;
PFN_Clear o_Clear = nullptr;
PFN_DrawPrimitive o_DrawPrimitive = nullptr;
PFN_DrawIndexedPrimitive o_DrawIndexedPrimitive = nullptr;
PFN_DrawPrimitiveUP o_DrawPrimitiveUP = nullptr;
PFN_DrawIndexedPrimitiveUP o_DrawIndexedPrimitiveUP = nullptr;
bool g_depthHooksInstalled = false;

std::mutex g_bridgeMutex;
// NODIX r138g: never destroyed when the process ends. A bridge still open then (the game closed without releasing its
// device - Outlast) was shut down from the DLL's static destructors, after the logger was already gone: 0xC0000005 in
// spdlog::logger::log (menu cleanup -> DeferredRelease). A device released while the game runs ends its bridge as before.
std::unordered_map<IDirect3DDevice9*, std::unique_ptr<Dx9wDx12Bridge>>& g_deviceBridges =
    *new std::unordered_map<IDirect3DDevice9*, std::unique_ptr<Dx9wDx12Bridge>>();
std::unordered_map<IDirect3DSwapChain9*, IDirect3DDevice9*> g_primarySwapchains;
thread_local bool g_inDevicePresent = false;
thread_local bool g_inCreateDevice = false;

void ResolveWindowSize(HWND hwnd, UINT& width, UINT& height)
{
    if ((width != 0 && height != 0) || hwnd == nullptr)
        return;

    RECT rect {};
    if (GetClientRect(hwnd, &rect))
    {
        if (width == 0 && rect.right > rect.left)
            width = static_cast<UINT>(rect.right - rect.left);
        if (height == 0 && rect.bottom > rect.top)
            height = static_cast<UINT>(rect.bottom - rect.top);
    }
}

void PrepareHiddenPresentParams(D3DPRESENT_PARAMETERS& pp, HWND hiddenHwnd, UINT width, UINT height)
{
    pp.hDeviceWindow = hiddenHwnd;
    pp.Windowed = TRUE;
    pp.FullScreen_RefreshRateInHz = 0;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    pp.BackBufferWidth = width;
    pp.BackBufferHeight = height;

    if (pp.BackBufferCount == 0)
        pp.BackBufferCount = 1;

    if (pp.BackBufferFormat == D3DFMT_UNKNOWN)
        pp.BackBufferFormat = D3DFMT_X8R8G8B8;

    if (pp.SwapEffect == D3DSWAPEFFECT_FLIP || pp.SwapEffect == D3DSWAPEFFECT_FLIPEX)
        pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
}

// NODIX r139: the DLLs the game's exe names in its import tables (plain and delay-loaded), lower case.
constexpr int kMaxImports = 256;
using ImportName = char[64];

int CollectExeImports(const BYTE* base, ImportName* out, int max)
{
    int count = 0;
    __try
    {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE)
            return 0;
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE)
            return 0;
        const auto* dirs = nt->OptionalHeader.DataDirectory;
        const DWORD imp = dirs[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
        if (imp != 0)
            for (auto* d = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + imp); d->Name != 0 && count < max;
                 ++d)
                strncpy_s(out[count++], reinterpret_cast<const char*>(base + d->Name), _TRUNCATE);
        const DWORD dly = dirs[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT].VirtualAddress;
        if (dly != 0)
            for (auto* d = reinterpret_cast<const IMAGE_DELAYLOAD_DESCRIPTOR*>(base + dly);
                 d->DllNameRVA != 0 && count < max; ++d)
                strncpy_s(out[count++], reinterpret_cast<const char*>(base + d->DllNameRVA), _TRUNCATE);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
    return count;
}

bool ExeImports(const char* dllName)
{
    static const std::vector<std::string> names = []
    {
        std::vector<std::string> list;
        auto* base = reinterpret_cast<const BYTE*>(GetModuleHandleW(nullptr));
        if (base == nullptr)
            return list;
        static ImportName raw[kMaxImports] = {};
        const int count = CollectExeImports(base, raw, kMaxImports);
        for (int i = 0; i < count; ++i)
        {
            std::string n = raw[i];
            std::transform(n.begin(), n.end(), n.begin(), [](unsigned char c) { return (char) std::tolower(c); });
            list.push_back(std::move(n));
        }
        return list;
    }();
    return std::find(names.begin(), names.end(), dllName) != names.end();
}

// NODIX r139: is this a DX9 game? Many DX10 / DX11 / DX12 games load d3d9.dll and make a D3D9 device of their own - to
// list the adapters and display modes, for a launcher, a video or a capability test - and r134-r138 bridged the first one
// of any size: the game was then shown as "D3D9" (its FG inputs locked to SM Tracking) and its real swapchain ran beside
// a second DX12 presenter. A device is bridged now only in a game that is DX9: OptiScaler installed as d3d9.dll (the
// user's own choice for the game), or an exe that imports d3d9.dll itself; and never once a DXGI / Vulkan game swapchain
// exists. [SuperMotion] Dx9Bridge=true / false in OptiScaler.ini decides it outright.
bool g_dx9GameConfirmed = false; // a bridge was made: the game's later devices (a Reset, a new device) are its own too

bool IsDx9Game()
{
    if (const auto& forced = Config::Instance()->SM_Dx9Bridge; forced.has_value())
        return forced.value();

    if (g_dx9GameConfirmed)
        return true;

    const auto& state = State::Instance();
    if (state.swapchainApi == API::DX11 || state.swapchainApi == API::DX12 || state.swapchainApi == API::Vulkan ||
        state.swapchainInteropApi == SwapchainInteropApi::Dx11wDx12)
    {
        static bool told = false;
        if (!told)
        {
            told = true;
            LOG_INFO("NODIX: a D3D9 device in a game that already presents through DXGI / Vulkan - left as it is");
        }
        return false;
    }

    if (state.workingMode == WorkingMode::D3d9 || ExeImports("d3d9.dll"))
        return true;

    static bool told = false;
    if (!told)
    {
        told = true;
        LOG_INFO("NODIX: a D3D9 device in a game whose exe does not import d3d9.dll (adapter probe, launcher or "
                 "video) - not bridged. Set [SuperMotion] Dx9Bridge=true if this game really is DX9");
    }
    return false;
}

bool ShouldBridgeDevice(D3DDEVTYPE deviceType, HWND focusHwnd, const D3DPRESENT_PARAMETERS* pp, HWND& outGameHwnd,
                        UINT& outWidth, UINT& outHeight)
{
    if (g_inCreateDevice || pp == nullptr || deviceType == D3DDEVTYPE_NULLREF)
        return false;

    if (!IsDx9Game())
        return false;

    outGameHwnd = pp->hDeviceWindow != nullptr ? pp->hDeviceWindow : focusHwnd;
    if (outGameHwnd == nullptr || !IsWindow(outGameHwnd))
        return false;

    outWidth = pp->BackBufferWidth;
    outHeight = pp->BackBufferHeight;
    ResolveWindowSize(outGameHwnd, outWidth, outHeight);

    if (outWidth < 256 || outHeight < 256)
        return false;

    if (Util::IsOverlaySwapchain(outGameHwnd, outWidth, outHeight))
        return false;

    // Only bridge one primary game swapchain at a time
    std::lock_guard<std::mutex> lock(g_bridgeMutex);
    if (!g_deviceBridges.empty())
        return false;

    return Config::Instance()->FGOutput.value_or_default() == FGOutput::SuperMotion ||
           Config::Instance()->OverlayMenu.value_or_default();
}

Dx9wDx12Bridge* FindBridge(IDirect3DDevice9* device)
{
    std::lock_guard<std::mutex> lock(g_bridgeMutex);
    auto it = g_deviceBridges.find(device);
    return it != g_deviceBridges.end() ? it->second.get() : nullptr;
}

void RegisterPrimarySwapChain(IDirect3DDevice9* device)
{
    if (device == nullptr)
        return;

    IDirect3DSwapChain9* sc0 = nullptr;
    if (SUCCEEDED(device->GetSwapChain(0, &sc0)) && sc0 != nullptr)
    {
        {
            std::lock_guard<std::mutex> lock(g_bridgeMutex);
            g_primarySwapchains[sc0] = device;
        }
        // NODIX r134: released with the lock let go. d3d9's Release runs through hkDeviceRelease (the detour sits on
        // the function's entry, which the swapchain's release reaches too), and that takes g_bridgeMutex: held here,
        // std::mutex threw "resource deadlock would occur" - Outlast (64-bit DX9) closed right after the bridge came up.
        sc0->Release();
    }
}

void UnregisterPrimarySwapChains(IDirect3DDevice9* device)
{
    for (auto it = g_primarySwapchains.begin(); it != g_primarySwapchains.end();)
    {
        if (it->second == device)
            it = g_primarySwapchains.erase(it);
        else
            ++it;
    }
}

VALIDATE_HOOK(hkSwapChainPresent, PFN_SwapChainPresent)
HRESULT WINAPI hkSwapChainPresent(IDirect3DSwapChain9* This, CONST RECT* pSourceRect, CONST RECT* pDestRect,
                                  HWND hDestWindowOverride, CONST RGNDATA* pDirtyRegion, DWORD dwFlags)
{
    if (g_inDevicePresent || State::Instance().isShuttingDown)
        return o_SwapChainPresent(This, pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion, dwFlags);

    IDirect3DDevice9* ownerDevice = nullptr;
    Dx9wDx12Bridge* bridge = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_bridgeMutex);
        auto scIt = g_primarySwapchains.find(This);
        if (scIt != g_primarySwapchains.end())
        {
            ownerDevice = scIt->second;
            auto bIt = g_deviceBridges.find(ownerDevice);
            if (bIt != g_deviceBridges.end())
                bridge = bIt->second.get();
        }
    }

    if (bridge != nullptr && ownerDevice != nullptr)
        bridge->OnPresent(ownerDevice);

    return o_SwapChainPresent(This, pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion, dwFlags);
}

VALIDATE_HOOK(hkDevicePresent, PFN_Present)
HRESULT WINAPI hkDevicePresent(IDirect3DDevice9* This, CONST RECT* pSourceRect, CONST RECT* pDestRect,
                               HWND hDestWindowOverride, CONST RGNDATA* pDirtyRegion)
{
    if (State::Instance().isShuttingDown)
        return o_Present(This, pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion);

    if (auto* bridge = FindBridge(This))
        bridge->OnPresent(This);

    g_inDevicePresent = true;
    const HRESULT hr = o_Present(This, pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion);
    g_inDevicePresent = false;
    return hr;
}

VALIDATE_HOOK(hkDevicePresentEx, PFN_PresentEx)
HRESULT WINAPI hkDevicePresentEx(IDirect3DDevice9Ex* This, CONST RECT* pSourceRect, CONST RECT* pDestRect,
                                 HWND hDestWindowOverride, CONST RGNDATA* pDirtyRegion, DWORD dwFlags)
{
    if (State::Instance().isShuttingDown)
        return o_PresentEx(This, pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion, dwFlags);

    if (auto* bridge = FindBridge(This))
        bridge->OnPresent(This);

    g_inDevicePresent = true;
    const HRESULT hr = o_PresentEx(This, pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion, dwFlags);
    g_inDevicePresent = false;
    return hr;
}

VALIDATE_HOOK(hkDeviceReset, PFN_Reset)
HRESULT WINAPI hkDeviceReset(IDirect3DDevice9* This, D3DPRESENT_PARAMETERS* pPresentationParameters)
{
    auto* bridge = FindBridge(This);
    if (bridge == nullptr || pPresentationParameters == nullptr)
        return o_Reset(This, pPresentationParameters);

    const D3DPRESENT_PARAMETERS callerCopy = *pPresentationParameters;
    D3DPRESENT_PARAMETERS localPP = *pPresentationParameters;

    HWND gameHwnd = localPP.hDeviceWindow != nullptr ? localPP.hDeviceWindow : bridge->GameHwnd();
    UINT newW = localPP.BackBufferWidth;
    UINT newH = localPP.BackBufferHeight;
    ResolveWindowSize(gameHwnd, newW, newH);
    const UINT interval = localPP.PresentationInterval;

    bridge->Depth().OnBeforeReset(); // NODIX r136 (our default-pool depth let go of before the Reset)
    bridge->OnBeforeReset();

    PrepareHiddenPresentParams(localPP, bridge->HiddenHwnd(), newW, newH);
    const HRESULT hr = o_Reset(This, &localPP);
    if (SUCCEEDED(hr))
    {
        *pPresentationParameters = localPP;
        pPresentationParameters->Windowed = callerCopy.Windowed;
        pPresentationParameters->hDeviceWindow = callerCopy.hDeviceWindow;

        RegisterPrimarySwapChain(This);
        bridge->OnAfterReset(This, localPP.BackBufferWidth, localPP.BackBufferHeight, interval);
        bridge->Depth().OnAfterReset(localPP, localPP.BackBufferWidth, localPP.BackBufferHeight); // NODIX r136
    }

    return hr;
}

VALIDATE_HOOK(hkDeviceResetEx, PFN_ResetEx)
HRESULT WINAPI hkDeviceResetEx(IDirect3DDevice9Ex* This, D3DPRESENT_PARAMETERS* pPresentationParameters,
                               D3DDISPLAYMODEEX* pFullscreenDisplayMode)
{
    auto* bridge = FindBridge(This);
    if (bridge == nullptr || pPresentationParameters == nullptr)
        return o_ResetEx(This, pPresentationParameters, pFullscreenDisplayMode);

    const D3DPRESENT_PARAMETERS callerCopy = *pPresentationParameters;
    D3DPRESENT_PARAMETERS localPP = *pPresentationParameters;

    HWND gameHwnd = localPP.hDeviceWindow != nullptr ? localPP.hDeviceWindow : bridge->GameHwnd();
    UINT newW = localPP.BackBufferWidth;
    UINT newH = localPP.BackBufferHeight;
    ResolveWindowSize(gameHwnd, newW, newH);
    const UINT interval = localPP.PresentationInterval;

    bridge->Depth().OnBeforeReset(); // NODIX r136 (our default-pool depth let go of before the Reset)
    bridge->OnBeforeReset();

    PrepareHiddenPresentParams(localPP, bridge->HiddenHwnd(), newW, newH);
    const HRESULT hr = o_ResetEx(This, &localPP, nullptr);
    if (SUCCEEDED(hr))
    {
        *pPresentationParameters = localPP;
        pPresentationParameters->Windowed = callerCopy.Windowed;
        pPresentationParameters->hDeviceWindow = callerCopy.hDeviceWindow;

        RegisterPrimarySwapChain(This);
        bridge->OnAfterReset(This, localPP.BackBufferWidth, localPP.BackBufferHeight, interval);
        bridge->Depth().OnAfterReset(localPP, localPP.BackBufferWidth, localPP.BackBufferHeight); // NODIX r136
    }

    return hr;
}

VALIDATE_HOOK(hkDeviceRelease, PFN_DeviceRelease)
ULONG WINAPI hkDeviceRelease(IDirect3DDevice9* This)
{
    // NODIX r134: never into d3d9 with g_bridgeMutex held - its Release can come back here on the same thread (see
    // RegisterPrimarySwapChain), and a std::mutex locked twice throws.
    bool bridged = false;
    {
        std::lock_guard<std::mutex> lock(g_bridgeMutex);
        bridged = g_deviceBridges.find(This) != g_deviceBridges.end();
    }

    std::unique_ptr<Dx9wDx12Bridge> ownedToDestroy;
    if (bridged)
    {
        This->AddRef();
        const ULONG curRef = o_DeviceRelease(This);
        if (curRef == 1)
        {
            std::lock_guard<std::mutex> lock(g_bridgeMutex);
            auto it = g_deviceBridges.find(This);
            if (it != g_deviceBridges.end())
            {
                ownedToDestroy = std::move(it->second);
                g_deviceBridges.erase(it);
                UnregisterPrimarySwapChains(This);
            }
        }
    }

    if (ownedToDestroy != nullptr)
        ownedToDestroy->Shutdown();

    return o_DeviceRelease(This);
}

// ---- NODIX r136: the game's depth (with_dx12/dx9_depth.h). Each lets the call through; the capture only watches,
// except CreateDepthStencilSurface, where a screen-sized depth is made as a readable INTZ texture in its place.
Dx9DepthCapture* DepthFor(IDirect3DDevice9* device)
{
    if (Dx9DepthCapture::t_internal)
        return nullptr;
    Dx9DepthCapture* d = Dx9DepthCapture::Active();
    return d != nullptr && d->Device() == device ? d : nullptr;
}

VALIDATE_HOOK(hkCreateTexture, PFN_CreateTexture)
HRESULT WINAPI hkCreateTexture(IDirect3DDevice9* This, UINT Width, UINT Height, UINT Levels, DWORD Usage,
                               D3DFORMAT Format, D3DPOOL Pool, IDirect3DTexture9** ppTexture, HANDLE* pSharedHandle)
{
    const HRESULT hr = o_CreateTexture(This, Width, Height, Levels, Usage, Format, Pool, ppTexture, pSharedHandle);
    if (SUCCEEDED(hr) && (Usage & D3DUSAGE_DEPTHSTENCIL) != 0 && ppTexture != nullptr && *ppTexture != nullptr)
        if (auto* d = DepthFor(This))
            d->OnTextureCreated(*ppTexture, Width, Height, Usage, Format);
    return hr;
}

VALIDATE_HOOK(hkCreateDepthStencilSurface, PFN_CreateDepthStencilSurface)
HRESULT WINAPI hkCreateDepthStencilSurface(IDirect3DDevice9* This, UINT Width, UINT Height, D3DFORMAT Format,
                                           D3DMULTISAMPLE_TYPE MultiSample, DWORD MultisampleQuality, BOOL Discard,
                                           IDirect3DSurface9** ppSurface, HANDLE* pSharedHandle)
{
    if (ppSurface != nullptr)
        if (auto* d = DepthFor(This); d != nullptr && d->ShouldReplace(Width, Height, Format, MultiSample, pSharedHandle))
            if (SUCCEEDED(d->CreateReplacement(Width, Height, ppSurface)))
                return D3D_OK;
    return o_CreateDepthStencilSurface(This, Width, Height, Format, MultiSample, MultisampleQuality, Discard, ppSurface,
                                       pSharedHandle);
}

VALIDATE_HOOK(hkSetDepthStencilSurface, PFN_SetDepthStencilSurface)
HRESULT WINAPI hkSetDepthStencilSurface(IDirect3DDevice9* This, IDirect3DSurface9* pNewZStencil)
{
    const HRESULT hr = o_SetDepthStencilSurface(This, pNewZStencil);
    if (SUCCEEDED(hr))
        if (auto* d = DepthFor(This))
            d->OnSetDepth(pNewZStencil);
    return hr;
}

VALIDATE_HOOK(hkClear, PFN_Clear)
HRESULT WINAPI hkClear(IDirect3DDevice9* This, DWORD Count, CONST D3DRECT* pRects, DWORD Flags, D3DCOLOR Color, float Z,
                       DWORD Stencil)
{
    if ((Flags & D3DCLEAR_ZBUFFER) != 0)
        if (auto* d = DepthFor(This))
            d->OnClear(Flags, Z);
    return o_Clear(This, Count, pRects, Flags, Color, Z, Stencil);
}

VALIDATE_HOOK(hkDrawPrimitive, PFN_DrawPrimitive)
HRESULT WINAPI hkDrawPrimitive(IDirect3DDevice9* This, D3DPRIMITIVETYPE PrimitiveType, UINT StartVertex,
                               UINT PrimitiveCount)
{
    if (auto* d = DepthFor(This))
        d->OnDraw(PrimitiveCount);
    return o_DrawPrimitive(This, PrimitiveType, StartVertex, PrimitiveCount);
}

VALIDATE_HOOK(hkDrawIndexedPrimitive, PFN_DrawIndexedPrimitive)
HRESULT WINAPI hkDrawIndexedPrimitive(IDirect3DDevice9* This, D3DPRIMITIVETYPE PrimitiveType, INT BaseVertexIndex,
                                      UINT MinVertexIndex, UINT NumVertices, UINT startIndex, UINT primCount)
{
    if (auto* d = DepthFor(This))
        d->OnDraw(primCount);
    return o_DrawIndexedPrimitive(This, PrimitiveType, BaseVertexIndex, MinVertexIndex, NumVertices, startIndex,
                                  primCount);
}

VALIDATE_HOOK(hkDrawPrimitiveUP, PFN_DrawPrimitiveUP)
HRESULT WINAPI hkDrawPrimitiveUP(IDirect3DDevice9* This, D3DPRIMITIVETYPE PrimitiveType, UINT PrimitiveCount,
                                 CONST void* pVertexStreamZeroData, UINT VertexStreamZeroStride)
{
    if (auto* d = DepthFor(This))
        d->OnDraw(PrimitiveCount);
    return o_DrawPrimitiveUP(This, PrimitiveType, PrimitiveCount, pVertexStreamZeroData, VertexStreamZeroStride);
}

VALIDATE_HOOK(hkDrawIndexedPrimitiveUP, PFN_DrawIndexedPrimitiveUP)
HRESULT WINAPI hkDrawIndexedPrimitiveUP(IDirect3DDevice9* This, D3DPRIMITIVETYPE PrimitiveType, UINT MinVertexIndex,
                                        UINT NumVertices, UINT PrimitiveCount, CONST void* pIndexData,
                                        D3DFORMAT IndexDataFormat, CONST void* pVertexStreamZeroData,
                                        UINT VertexStreamZeroStride)
{
    if (auto* d = DepthFor(This))
        d->OnDraw(PrimitiveCount);
    return o_DrawIndexedPrimitiveUP(This, PrimitiveType, MinVertexIndex, NumVertices, PrimitiveCount, pIndexData,
                                    IndexDataFormat, pVertexStreamZeroData, VertexStreamZeroStride);
}

bool DepthWanted()
{
    return Config::Instance()->SM_Dx9Depth.value_or_default() &&
           Config::Instance()->FGOutput.value_or_default() == FGOutput::SuperMotion;
}

void InstallDepthHooks(IDirect3DDevice9* device)
{
    std::lock_guard<std::mutex> lock(g_hookMutex);
    if (g_depthHooksInstalled || device == nullptr)
        return;

    void** vtable = *reinterpret_cast<void***>(device);
    o_CreateTexture = reinterpret_cast<PFN_CreateTexture>(vtable[23]);
    o_CreateDepthStencilSurface = reinterpret_cast<PFN_CreateDepthStencilSurface>(vtable[29]);
    o_SetDepthStencilSurface = reinterpret_cast<PFN_SetDepthStencilSurface>(vtable[39]);
    o_Clear = reinterpret_cast<PFN_Clear>(vtable[43]);
    o_DrawPrimitive = reinterpret_cast<PFN_DrawPrimitive>(vtable[81]);
    o_DrawIndexedPrimitive = reinterpret_cast<PFN_DrawIndexedPrimitive>(vtable[82]);
    o_DrawPrimitiveUP = reinterpret_cast<PFN_DrawPrimitiveUP>(vtable[83]);
    o_DrawIndexedPrimitiveUP = reinterpret_cast<PFN_DrawIndexedPrimitiveUP>(vtable[84]);

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(&reinterpret_cast<PVOID&>(o_CreateTexture), hkCreateTexture);
    DetourAttach(&reinterpret_cast<PVOID&>(o_CreateDepthStencilSurface), hkCreateDepthStencilSurface);
    DetourAttach(&reinterpret_cast<PVOID&>(o_SetDepthStencilSurface), hkSetDepthStencilSurface);
    DetourAttach(&reinterpret_cast<PVOID&>(o_Clear), hkClear);
    DetourAttach(&reinterpret_cast<PVOID&>(o_DrawPrimitive), hkDrawPrimitive);
    DetourAttach(&reinterpret_cast<PVOID&>(o_DrawIndexedPrimitive), hkDrawIndexedPrimitive);
    DetourAttach(&reinterpret_cast<PVOID&>(o_DrawPrimitiveUP), hkDrawPrimitiveUP);
    DetourAttach(&reinterpret_cast<PVOID&>(o_DrawIndexedPrimitiveUP), hkDrawIndexedPrimitiveUP);
    if (DetourTransactionCommit() == NO_ERROR)
    {
        g_depthHooksInstalled = true;
        LOG_INFO("D3D9 depth hooks installed");
    }
    else
        LOG_WARN("D3D9 depth hooks could not be installed - the game's depth is not read");
}

// After the bridge came up: the capture on, and the device's automatic depth made readable.
void StartDepth(Dx9wDx12Bridge* bridge, IDirect3DDevice9* device, const D3DPRESENT_PARAMETERS& pp)
{
    if (bridge == nullptr || device == nullptr || !DepthWanted())
        return;
    InstallDepthHooks(device);
    if (g_depthHooksInstalled && bridge->Depth().Begin(device, pp.BackBufferWidth, pp.BackBufferHeight))
        bridge->Depth().ReplaceAutoDepth(pp);
}

void InstallDeviceHooks(IDirect3DDevice9* device)
{
    if (device == nullptr)
        return;

    std::lock_guard<std::mutex> lock(g_hookMutex);

    void** vtable = *reinterpret_cast<void***>(device);
    if (!g_deviceHooksInstalled)
    {
        o_DeviceRelease = reinterpret_cast<PFN_DeviceRelease>(vtable[2]);
        o_Reset = reinterpret_cast<PFN_Reset>(vtable[16]);
        o_Present = reinterpret_cast<PFN_Present>(vtable[17]);

        DetourTransactionBegin();
        DetourUpdateThread(GetCurrentThread());
        DetourAttach(&reinterpret_cast<PVOID&>(o_DeviceRelease), hkDeviceRelease);
        DetourAttach(&reinterpret_cast<PVOID&>(o_Reset), hkDeviceReset);
        DetourAttach(&reinterpret_cast<PVOID&>(o_Present), hkDevicePresent);
        if (DetourTransactionCommit() == NO_ERROR)
            g_deviceHooksInstalled = true;
    }

    IDirect3DDevice9Ex* devEx = nullptr;
    if (!g_deviceExHooksInstalled && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&devEx))) && devEx != nullptr)
    {
        void** exVtable = *reinterpret_cast<void***>(devEx);
        o_PresentEx = reinterpret_cast<PFN_PresentEx>(exVtable[121]);
        o_ResetEx = reinterpret_cast<PFN_ResetEx>(exVtable[132]);

        DetourTransactionBegin();
        DetourUpdateThread(GetCurrentThread());
        DetourAttach(&reinterpret_cast<PVOID&>(o_PresentEx), hkDevicePresentEx);
        DetourAttach(&reinterpret_cast<PVOID&>(o_ResetEx), hkDeviceResetEx);
        if (DetourTransactionCommit() == NO_ERROR)
            g_deviceExHooksInstalled = true;

        devEx->Release();
    }

    if (!g_swapchainHookInstalled)
    {
        IDirect3DSwapChain9* sc0 = nullptr;
        if (SUCCEEDED(device->GetSwapChain(0, &sc0)) && sc0 != nullptr)
        {
            void** scVtable = *reinterpret_cast<void***>(sc0);
            o_SwapChainPresent = reinterpret_cast<PFN_SwapChainPresent>(scVtable[3]);

            DetourTransactionBegin();
            DetourUpdateThread(GetCurrentThread());
            DetourAttach(&reinterpret_cast<PVOID&>(o_SwapChainPresent), hkSwapChainPresent);
            if (DetourTransactionCommit() == NO_ERROR)
                g_swapchainHookInstalled = true;

            sc0->Release();
        }
    }
}

VALIDATE_HOOK(hkCreateDevice, PFN_CreateDevice)
HRESULT WINAPI hkCreateDevice(IDirect3D9* This, UINT Adapter, D3DDEVTYPE DeviceType, HWND hFocusWindow,
                              DWORD BehaviorFlags, D3DPRESENT_PARAMETERS* pPresentationParameters,
                              IDirect3DDevice9** ppReturnedDeviceInterface)
{
    HWND gameHwnd = nullptr;
    UINT width = 0;
    UINT height = 0;

    if (ppReturnedDeviceInterface != nullptr &&
        ShouldBridgeDevice(DeviceType, hFocusWindow, pPresentationParameters, gameHwnd, width, height))
    {
        HWND hiddenHwnd = nullptr;
        try
        {
            hiddenHwnd = CreateHiddenSwapchainWindow();
        }
        catch (...)
        {
            hiddenHwnd = nullptr;
        }

        if (hiddenHwnd != nullptr)
        {
            const D3DPRESENT_PARAMETERS callerCopy = *pPresentationParameters;
            D3DPRESENT_PARAMETERS localPP = *pPresentationParameters;
            PrepareHiddenPresentParams(localPP, hiddenHwnd, width, height);

            g_inCreateDevice = true;
            HRESULT hr = o_CreateDevice(This, Adapter, DeviceType, hFocusWindow, BehaviorFlags, &localPP,
                                        ppReturnedDeviceInterface);
            g_inCreateDevice = false;

            if (SUCCEEDED(hr) && *ppReturnedDeviceInterface != nullptr)
            {
                auto bridge = std::make_unique<Dx9wDx12Bridge>();
                if (State::Instance().activeFgInput == FGInput::NoFG &&
                    Config::Instance()->FGOutput.value_or_default() == FGOutput::SuperMotion &&
                    Config::Instance()->FGEnabled.value_or_default())
                {
                    State::Instance().activeFgOutput = FGOutput::SuperMotion;
                    Config::Instance()->SM_Tracking.set_volatile_value(true);
                }

                State::Instance().nodixDx9InProcess = true; // (before Init: it makes the swap chain, which reads it)
                if (bridge->Init(*ppReturnedDeviceInterface, gameHwnd, hiddenHwnd, localPP.BackBufferWidth,
                                 localPP.BackBufferHeight, callerCopy.PresentationInterval, !callerCopy.Windowed))
                {
                    *pPresentationParameters = localPP;
                    pPresentationParameters->Windowed = callerCopy.Windowed;
                    pPresentationParameters->hDeviceWindow = callerCopy.hDeviceWindow;

                    InstallDeviceHooks(*ppReturnedDeviceInterface);
                    RegisterPrimarySwapChain(*ppReturnedDeviceInterface);
                    StartDepth(bridge.get(), *ppReturnedDeviceInterface, localPP); // NODIX r136
                    g_dx9GameConfirmed = true;                                       // NODIX r139

                    std::lock_guard<std::mutex> lock(g_bridgeMutex);
                    g_deviceBridges[*ppReturnedDeviceInterface] = std::move(bridge);
                    return hr;
                }

                // Bridge unavailable (e.g. no D3D12 support): fall back to unbridged native D3D9 device
                State::Instance().nodixDx9InProcess = false;
                (*ppReturnedDeviceInterface)->Release();
                *ppReturnedDeviceInterface = nullptr;
            }
        }
    }

    g_inCreateDevice = true;
    const HRESULT fallbackHr = o_CreateDevice(This, Adapter, DeviceType, hFocusWindow, BehaviorFlags,
                                              pPresentationParameters, ppReturnedDeviceInterface);
    g_inCreateDevice = false;
    return fallbackHr;
}

VALIDATE_HOOK(hkCreateDeviceEx, PFN_CreateDeviceEx)
HRESULT WINAPI hkCreateDeviceEx(IDirect3D9Ex* This, UINT Adapter, D3DDEVTYPE DeviceType, HWND hFocusWindow,
                                DWORD BehaviorFlags, D3DPRESENT_PARAMETERS* pPresentationParameters,
                                D3DDISPLAYMODEEX* pFullscreenDisplayMode, IDirect3DDevice9Ex** ppReturnedDeviceInterface)
{
    HWND gameHwnd = nullptr;
    UINT width = 0;
    UINT height = 0;

    if (ppReturnedDeviceInterface != nullptr &&
        ShouldBridgeDevice(DeviceType, hFocusWindow, pPresentationParameters, gameHwnd, width, height))
    {
        HWND hiddenHwnd = nullptr;
        try
        {
            hiddenHwnd = CreateHiddenSwapchainWindow();
        }
        catch (...)
        {
            hiddenHwnd = nullptr;
        }

        if (hiddenHwnd != nullptr)
        {
            const D3DPRESENT_PARAMETERS callerCopy = *pPresentationParameters;
            D3DPRESENT_PARAMETERS localPP = *pPresentationParameters;
            PrepareHiddenPresentParams(localPP, hiddenHwnd, width, height);

            g_inCreateDevice = true;
            HRESULT hr = o_CreateDeviceEx(This, Adapter, DeviceType, hFocusWindow, BehaviorFlags, &localPP, nullptr,
                                          ppReturnedDeviceInterface);
            g_inCreateDevice = false;

            if (SUCCEEDED(hr) && *ppReturnedDeviceInterface != nullptr)
            {
                if (State::Instance().activeFgInput == FGInput::NoFG &&
                    Config::Instance()->FGOutput.value_or_default() == FGOutput::SuperMotion &&
                    Config::Instance()->FGEnabled.value_or_default())
                {
                    State::Instance().activeFgOutput = FGOutput::SuperMotion;
                    Config::Instance()->SM_Tracking.set_volatile_value(true);
                }

                auto bridge = std::make_unique<Dx9wDx12Bridge>();
                State::Instance().nodixDx9InProcess = true; // (before Init: it makes the swap chain, which reads it)
                if (bridge->Init(*ppReturnedDeviceInterface, gameHwnd, hiddenHwnd, localPP.BackBufferWidth,
                                 localPP.BackBufferHeight, callerCopy.PresentationInterval, !callerCopy.Windowed))
                {
                    *pPresentationParameters = localPP;
                    pPresentationParameters->Windowed = callerCopy.Windowed;
                    pPresentationParameters->hDeviceWindow = callerCopy.hDeviceWindow;

                    InstallDeviceHooks(*ppReturnedDeviceInterface);
                    RegisterPrimarySwapChain(*ppReturnedDeviceInterface);
                    StartDepth(bridge.get(), *ppReturnedDeviceInterface, localPP); // NODIX r136
                    g_dx9GameConfirmed = true;                                       // NODIX r139

                    std::lock_guard<std::mutex> lock(g_bridgeMutex);
                    g_deviceBridges[*ppReturnedDeviceInterface] = std::move(bridge);
                    return hr;
                }

                State::Instance().nodixDx9InProcess = false;
                (*ppReturnedDeviceInterface)->Release();
                *ppReturnedDeviceInterface = nullptr;
            }
        }
    }

    g_inCreateDevice = true;
    const HRESULT fallbackHr = o_CreateDeviceEx(This, Adapter, DeviceType, hFocusWindow, BehaviorFlags,
                                                pPresentationParameters, pFullscreenDisplayMode,
                                                ppReturnedDeviceInterface);
    g_inCreateDevice = false;
    return fallbackHr;
}

void HookDirect3D9Object(IDirect3D9* d3d9Obj, bool isEx)
{
    if (d3d9Obj == nullptr)
        return;

    std::lock_guard<std::mutex> lock(g_hookMutex);

    void** vtable = *reinterpret_cast<void***>(d3d9Obj);
    if (!g_d3d9InterfaceHooked)
    {
        o_CreateDevice = reinterpret_cast<PFN_CreateDevice>(vtable[16]);

        DetourTransactionBegin();
        DetourUpdateThread(GetCurrentThread());
        DetourAttach(&reinterpret_cast<PVOID&>(o_CreateDevice), hkCreateDevice);
        if (DetourTransactionCommit() == NO_ERROR)
            g_d3d9InterfaceHooked = true;
    }

    if (isEx && !g_d3d9ExInterfaceHooked)
    {
        o_CreateDeviceEx = reinterpret_cast<PFN_CreateDeviceEx>(vtable[20]);

        DetourTransactionBegin();
        DetourUpdateThread(GetCurrentThread());
        DetourAttach(&reinterpret_cast<PVOID&>(o_CreateDeviceEx), hkCreateDeviceEx);
        if (DetourTransactionCommit() == NO_ERROR)
            g_d3d9ExInterfaceHooked = true;
    }
}

IDirect3D9* WINAPI hkDirect3DCreate9(UINT SDKVersion)
{
    LOG_DEBUG("SDKVersion: {}", SDKVersion);
    IDirect3D9* res = o_Direct3DCreate9 != nullptr ? o_Direct3DCreate9(SDKVersion) : nullptr;
    HookDirect3D9Object(res, false);
    return res;
}

HRESULT WINAPI hkDirect3DCreate9Ex(UINT SDKVersion, IDirect3D9Ex** ppD3D)
{
    LOG_DEBUG("SDKVersion: {}", SDKVersion);
    const HRESULT hr =
        o_Direct3DCreate9Ex != nullptr ? o_Direct3DCreate9Ex(SDKVersion, ppD3D) : D3DERR_NOTAVAILABLE;
    if (SUCCEEDED(hr) && ppD3D != nullptr && *ppD3D != nullptr)
        HookDirect3D9Object(*ppD3D, true);
    return hr;
}
} // namespace

void D3D9Hooks::Init(HMODULE d3d9Mod)
{
    if (d3d9Mod == nullptr)
        return;

    std::lock_guard<std::mutex> lock(g_hookMutex);
    g_d3d9OriginalModule = d3d9Mod;
    if (o_Direct3DCreate9 == nullptr)
        o_Direct3DCreate9 =
            reinterpret_cast<PFN_Direct3DCreate9>(KernelBaseProxy::GetProcAddress_()(d3d9Mod, "Direct3DCreate9"));
    if (o_Direct3DCreate9Ex == nullptr)
        o_Direct3DCreate9Ex =
            reinterpret_cast<PFN_Direct3DCreate9Ex>(KernelBaseProxy::GetProcAddress_()(d3d9Mod, "Direct3DCreate9Ex"));
}

void D3D9Hooks::Hook(HMODULE d3d9Mod)
{
    if (d3d9Mod == nullptr || d3d9Mod == dllModule)
        return;

    Init(d3d9Mod);

    std::lock_guard<std::mutex> lock(g_hookMutex);
    if (g_d3d9CreateHooked)
        return;

    if (o_Direct3DCreate9 != nullptr || o_Direct3DCreate9Ex != nullptr)
    {
        DetourTransactionBegin();
        DetourUpdateThread(GetCurrentThread());
        if (o_Direct3DCreate9 != nullptr)
            DetourAttach(&reinterpret_cast<PVOID&>(o_Direct3DCreate9), hkDirect3DCreate9);
        if (o_Direct3DCreate9Ex != nullptr)
            DetourAttach(&reinterpret_cast<PVOID&>(o_Direct3DCreate9Ex), hkDirect3DCreate9Ex);
        if (DetourTransactionCommit() == NO_ERROR)
        {
            g_d3d9CreateHooked = true;
            LOG_INFO("D3D9 hooks installed");
        }
    }
}

void D3D9Hooks::Unhook()
{
    std::lock_guard<std::mutex> lock(g_hookMutex);
    if (!g_d3d9CreateHooked && !g_d3d9InterfaceHooked && !g_d3d9ExInterfaceHooked && !g_deviceHooksInstalled &&
        !g_deviceExHooksInstalled && !g_swapchainHookInstalled && !g_depthHooksInstalled)
        return;

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());

    if (g_d3d9CreateHooked)
    {
        if (o_Direct3DCreate9 != nullptr)
            DetourDetach(&reinterpret_cast<PVOID&>(o_Direct3DCreate9), hkDirect3DCreate9);
        if (o_Direct3DCreate9Ex != nullptr)
            DetourDetach(&reinterpret_cast<PVOID&>(o_Direct3DCreate9Ex), hkDirect3DCreate9Ex);
    }
    if (g_d3d9InterfaceHooked && o_CreateDevice != nullptr)
        DetourDetach(&reinterpret_cast<PVOID&>(o_CreateDevice), hkCreateDevice);
    if (g_d3d9ExInterfaceHooked && o_CreateDeviceEx != nullptr)
        DetourDetach(&reinterpret_cast<PVOID&>(o_CreateDeviceEx), hkCreateDeviceEx);
    if (g_deviceHooksInstalled)
    {
        DetourDetach(&reinterpret_cast<PVOID&>(o_DeviceRelease), hkDeviceRelease);
        DetourDetach(&reinterpret_cast<PVOID&>(o_Reset), hkDeviceReset);
        DetourDetach(&reinterpret_cast<PVOID&>(o_Present), hkDevicePresent);
    }
    if (g_deviceExHooksInstalled)
    {
        DetourDetach(&reinterpret_cast<PVOID&>(o_PresentEx), hkDevicePresentEx);
        DetourDetach(&reinterpret_cast<PVOID&>(o_ResetEx), hkDeviceResetEx);
    }
    if (g_swapchainHookInstalled && o_SwapChainPresent != nullptr)
        DetourDetach(&reinterpret_cast<PVOID&>(o_SwapChainPresent), hkSwapChainPresent);
    if (g_depthHooksInstalled)
    {
        DetourDetach(&reinterpret_cast<PVOID&>(o_CreateTexture), hkCreateTexture);
        DetourDetach(&reinterpret_cast<PVOID&>(o_CreateDepthStencilSurface), hkCreateDepthStencilSurface);
        DetourDetach(&reinterpret_cast<PVOID&>(o_SetDepthStencilSurface), hkSetDepthStencilSurface);
        DetourDetach(&reinterpret_cast<PVOID&>(o_Clear), hkClear);
        DetourDetach(&reinterpret_cast<PVOID&>(o_DrawPrimitive), hkDrawPrimitive);
        DetourDetach(&reinterpret_cast<PVOID&>(o_DrawIndexedPrimitive), hkDrawIndexedPrimitive);
        DetourDetach(&reinterpret_cast<PVOID&>(o_DrawPrimitiveUP), hkDrawPrimitiveUP);
        DetourDetach(&reinterpret_cast<PVOID&>(o_DrawIndexedPrimitiveUP), hkDrawIndexedPrimitiveUP);
    }

    DetourTransactionCommit();

    g_d3d9CreateHooked = false;
    g_d3d9InterfaceHooked = false;
    g_d3d9ExInterfaceHooked = false;
    g_deviceHooksInstalled = false;
    g_deviceExHooksInstalled = false;
    g_swapchainHookInstalled = false;
    g_depthHooksInstalled = false;
}

IDirect3D9* D3D9Hooks::Direct3DCreate9_Export(UINT SDKVersion)
{
    if (g_d3d9OriginalModule != nullptr && o_Direct3DCreate9 == nullptr)
        Init(g_d3d9OriginalModule);

    if (o_Direct3DCreate9 == nullptr)
        return nullptr;

    IDirect3D9* res = o_Direct3DCreate9(SDKVersion);
    if (State::Instance().workingMode == WorkingMode::D3d9)
        HookDirect3D9Object(res, false);
    return res;
}

HRESULT D3D9Hooks::Direct3DCreate9Ex_Export(UINT SDKVersion, IDirect3D9Ex** ppD3D)
{
    if (g_d3d9OriginalModule != nullptr && o_Direct3DCreate9Ex == nullptr)
        Init(g_d3d9OriginalModule);

    if (o_Direct3DCreate9Ex == nullptr)
        return D3DERR_NOTAVAILABLE;

    const HRESULT hr = o_Direct3DCreate9Ex(SDKVersion, ppD3D);
    if (State::Instance().workingMode == WorkingMode::D3d9 && SUCCEEDED(hr) && ppD3D != nullptr && *ppD3D != nullptr)
        HookDirect3D9Object(*ppD3D, true);
    return hr;
}
