// 32-bit D3D9 test for the NODIX d3d9 proxy: an "overlay" that hooks the device vtable before the proxy and hooks it
// again after it (as Steam's / Epic's overlays do), so that the overlay's original is the proxy's hook and the proxy's
// original is the overlay's: Release / Reset / Present go round for ever unless the proxy ends the loop.
// Usage: dx9_loop_test.exe [--no-overlay] [--frames N]
#include <windows.h>
#include <d3d9.h>
#include <cstdio>
#include <cwchar>

#pragma comment(lib, "user32.lib")

using PFN_Create9 = IDirect3D9*(WINAPI*)(UINT);
using PFN_Release = ULONG(WINAPI*)(IDirect3DDevice9*);
using PFN_Reset = HRESULT(WINAPI*)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
using PFN_Present = HRESULT(WINAPI*)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);

static PFN_Release s_release = nullptr;
static PFN_Reset s_reset = nullptr;
static PFN_Present s_present = nullptr;
static volatile LONG n_release = 0, n_reset = 0, n_present = 0;

static ULONG WINAPI ovRelease(IDirect3DDevice9* d)
{
    InterlockedIncrement(&n_release);
    return s_release(d);
}
static HRESULT WINAPI ovReset(IDirect3DDevice9* d, D3DPRESENT_PARAMETERS* pp)
{
    InterlockedIncrement(&n_reset);
    return s_reset(d, pp);
}
static HRESULT WINAPI ovPresent(IDirect3DDevice9* d, const RECT* a, const RECT* b, HWND w, const RGNDATA* r)
{
    InterlockedIncrement(&n_present);
    return s_present(d, a, b, w, r);
}

using PFN_CreateDevice = HRESULT(WINAPI*)(IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS*,
                                          IDirect3DDevice9**);
static PFN_CreateDevice s_create = nullptr;
static void OverlayHook(IDirect3DDevice9* dev, const char* when);
// the overlay hooks every new device inside CreateDevice, before whoever called it (as Steam's overlay does)
static HRESULT WINAPI ovCreateDevice(IDirect3D9* d3d, UINT a, D3DDEVTYPE t, HWND w, DWORD f, D3DPRESENT_PARAMETERS* pp,
                                     IDirect3DDevice9** out)
{
    HRESULT hr = s_create(d3d, a, t, w, f, pp, out);
    if (SUCCEEDED(hr) && out != nullptr && *out != nullptr)
        OverlayHook(*out, "inside CreateDevice");
    return hr;
}

static void Put(void** vt, int i, void* fn)
{
    DWORD old = 0;
    VirtualProtect(&vt[i], sizeof(void*), PAGE_EXECUTE_READWRITE, &old);
    vt[i] = fn;
    VirtualProtect(&vt[i], sizeof(void*), old, &old);
}

// the overlay (re)hooks: whatever is in the slot now becomes its original
static void OverlayHook(IDirect3DDevice9* dev, const char* when)
{
    void** vt = *reinterpret_cast<void***>(dev);
    if (vt[2] != (void*)&ovRelease) { s_release = (PFN_Release)vt[2]; Put(vt, 2, (void*)&ovRelease); }
    if (vt[16] != (void*)&ovReset) { s_reset = (PFN_Reset)vt[16]; Put(vt, 16, (void*)&ovReset); }
    if (vt[17] != (void*)&ovPresent) { s_present = (PFN_Present)vt[17]; Put(vt, 17, (void*)&ovPresent); }
    printf("overlay hooked (%s): Release->%p Reset->%p Present->%p\n", when, (void*)s_release, (void*)s_reset,
           (void*)s_present);
}

static HWND MakeWindow(int w, int h, bool show)
{
    WNDCLASSW wc {};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"nodix_dx9_loop_test";
    RegisterClassW(&wc);
    HWND hw = CreateWindowW(wc.lpszClassName, L"NODIX DX9 loop test", WS_OVERLAPPEDWINDOW, 100, 100, w, h, nullptr,
                            nullptr, wc.hInstance, nullptr);
    if (show)
        ShowWindow(hw, SW_SHOW);
    return hw;
}

static void Pump()
{
    MSG m;
    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE))
    {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
}

static IDirect3DDevice9* MakeDevice(IDirect3D9* d3d, HWND hw, UINT w, UINT h, D3DPRESENT_PARAMETERS& pp)
{
    ZeroMemory(&pp, sizeof(pp));
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.BackBufferWidth = w;
    pp.BackBufferHeight = h;
    pp.hDeviceWindow = hw;
    pp.EnableAutoDepthStencil = TRUE;
    pp.AutoDepthStencilFormat = D3DFMT_D24S8;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_ONE;
    IDirect3DDevice9* dev = nullptr;
    HRESULT hr = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hw, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev);
    printf("CreateDevice %ux%u: 0x%08lX\n", w, h, hr);
    return SUCCEEDED(hr) ? dev : nullptr;
}

static void Frames(IDirect3DDevice9* dev, int n, int start)
{
    for (int i = 0; i < n; ++i)
    {
        Pump();
        const int k = start + i;
        dev->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER,
                   D3DCOLOR_XRGB((k * 3) & 255, (k * 5) & 255, (k * 7) & 255), 1.0f, 0);
        dev->BeginScene();
        dev->EndScene();
        dev->Present(nullptr, nullptr, nullptr, nullptr);
    }
}

int wmain(int argc, wchar_t** argv)
{
    bool overlay = true;
    int frames = 300;
    for (int i = 1; i < argc; ++i)
    {
        if (wcscmp(argv[i], L"--no-overlay") == 0)
            overlay = false;
        else if (wcscmp(argv[i], L"--frames") == 0 && i + 1 < argc)
            frames = _wtoi(argv[++i]);
    }
    setvbuf(stdout, nullptr, _IONBF, 0);

    // 1) the overlay hooks first, on a device of Windows' own d3d9 (the vtable is shared by every HAL device)
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    wcscat_s(sys, L"\\d3d9.dll");
    HMODULE real = LoadLibraryW(sys);
    auto realCreate = (PFN_Create9)GetProcAddress(real, "Direct3DCreate9");
    IDirect3D9* d3dReal = realCreate(D3D_SDK_VERSION);
    D3DPRESENT_PARAMETERS ppA;
    HWND hwA = MakeWindow(320, 320, false);
    IDirect3DDevice9* devA = MakeDevice(d3dReal, hwA, 300, 300, ppA);
    if (devA == nullptr)
        return 2;
    {
        void** vt = *reinterpret_cast<void***>(devA);
        printf("devA vtable %p (d3d9 base %p, rva 0x%IX)\n", (void*)vt, (void*)real, (size_t)((char*)vt - (char*)real));
        MEMORY_BASIC_INFORMATION mbi {};
        VirtualQuery(vt, &mbi, sizeof(mbi));
        printf("vtable page: base %p alloc %p protect 0x%lX type 0x%lX\n", mbi.BaseAddress, mbi.AllocationBase,
               mbi.Protect, mbi.Type);
        const int slots[] = {2, 16, 17};
        for (int si : slots)
        {
            HMODULE m = nullptr;
            wchar_t nm[MAX_PATH] = L"?";
            if (GetModuleHandleExW(6, (LPCWSTR)vt[si], &m))
                GetModuleFileNameW(m, nm, MAX_PATH);
            printf("  slot %d -> %p in %ls\n", si, vt[si], nm);
        }
        if (wcsstr(GetCommandLineW(), L"--probe")) return 0;
    }
    if (overlay)
    {
        void** vt3 = *reinterpret_cast<void***>(d3dReal);
        s_create = (PFN_CreateDevice)vt3[16];
        Put(vt3, 16, (void*)&ovCreateDevice);
        printf("overlay hooked IDirect3D9::CreateDevice (vtable %p)\n", (void*)vt3);
    }

    // 2) the game's device through the proxy (d3d9.dll beside this exe)
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    *wcsrchr(self, L'\\') = 0;
    wcscat_s(self, L"\\d3d9.dll");
    HMODULE proxy = LoadLibraryW(self);
    printf("proxy %ls: %p (real %p)\n", self, (void*)proxy, (void*)real);
    if (proxy == nullptr || proxy == real)
        return 3;
    auto proxyCreate = (PFN_Create9)GetProcAddress(proxy, "Direct3DCreate9");
    IDirect3D9* d3d = proxyCreate(D3D_SDK_VERSION);
    printf("proxy's IDirect3D9 vtable %p, CreateDevice slot %p\n", (void*)*reinterpret_cast<void***>(d3d),
           (*reinterpret_cast<void***>(d3d))[16]);
    D3DPRESENT_PARAMETERS ppB;
    HWND hwB = MakeWindow(1296, 759, true);
    IDirect3DDevice9* dev = MakeDevice(d3d, hwB, 1280, 720, ppB);
    if (dev == nullptr)
        return 4;

    // 3) the overlay hooks again behind the proxy: overlay -> proxy -> overlay -> ...
    if (overlay)
        OverlayHook(dev, "after the proxy");

    Frames(dev, frames, 0);
    printf("frames done (overlay saw %ld Presents)\n", n_present);

    D3DPRESENT_PARAMETERS ppR = ppB;
    HRESULT hr = dev->Reset(&ppR);
    printf("Reset: 0x%08lX (overlay saw %ld Resets)\n", hr, n_reset);
    Frames(dev, frames / 2, frames);

    dev->AddRef();
    ULONG left = dev->Release();
    printf("AddRef + Release: %lu left\n", left);
    left = dev->Release();
    printf("final Release of the game's device: %lu left (overlay saw %ld Releases)\n", left, n_release);
    left = devA->Release();
    printf("Release of the overlay's device: %lu left\n", left);
    d3d->Release();
    d3dReal->Release();
    printf("PASS\n");
    return 0;
}
