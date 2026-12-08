#pragma once

#include "SysUtils.h"
#include "shared.h"

#include <d3d9.h>
#include <hooks/D3D9_Hooks.h>
#include <proxies/KernelBase_Proxy.h>

struct d3d9_dll
{
    HMODULE dll = nullptr;
    FARPROC Direct3DCreate9 = nullptr;
    FARPROC Direct3DCreate9Ex = nullptr;
    FARPROC Direct3DCreate9On12 = nullptr;
    FARPROC Direct3DCreate9On12Ex = nullptr;
    FARPROC D3DPERF_BeginEvent = nullptr;
    FARPROC D3DPERF_EndEvent = nullptr;
    FARPROC D3DPERF_GetStatus = nullptr;
    FARPROC D3DPERF_QueryRepeatFrame = nullptr;
    FARPROC D3DPERF_SetMarker = nullptr;
    FARPROC D3DPERF_SetOptions = nullptr;
    FARPROC D3DPERF_SetRegion = nullptr;
    FARPROC DebugSetLevel = nullptr;
    FARPROC DebugSetMute = nullptr;
    FARPROC Direct3DShaderValidatorCreate9 = nullptr;
    FARPROC PSGPError = nullptr;
    FARPROC PSGPSampleTexture = nullptr;

    void LoadOriginalLibrary(HMODULE module)
    {
        dll = module;
        shared.LoadOriginalLibrary(dll);

        Direct3DCreate9 = KernelBaseProxy::GetProcAddress_()(dll, "Direct3DCreate9");
        Direct3DCreate9Ex = KernelBaseProxy::GetProcAddress_()(dll, "Direct3DCreate9Ex");
        Direct3DCreate9On12 = KernelBaseProxy::GetProcAddress_()(dll, "Direct3DCreate9On12");
        Direct3DCreate9On12Ex = KernelBaseProxy::GetProcAddress_()(dll, "Direct3DCreate9On12Ex");
        D3DPERF_BeginEvent = KernelBaseProxy::GetProcAddress_()(dll, "D3DPERF_BeginEvent");
        D3DPERF_EndEvent = KernelBaseProxy::GetProcAddress_()(dll, "D3DPERF_EndEvent");
        D3DPERF_GetStatus = KernelBaseProxy::GetProcAddress_()(dll, "D3DPERF_GetStatus");
        D3DPERF_QueryRepeatFrame = KernelBaseProxy::GetProcAddress_()(dll, "D3DPERF_QueryRepeatFrame");
        D3DPERF_SetMarker = KernelBaseProxy::GetProcAddress_()(dll, "D3DPERF_SetMarker");
        D3DPERF_SetOptions = KernelBaseProxy::GetProcAddress_()(dll, "D3DPERF_SetOptions");
        D3DPERF_SetRegion = KernelBaseProxy::GetProcAddress_()(dll, "D3DPERF_SetRegion");
        DebugSetLevel = KernelBaseProxy::GetProcAddress_()(dll, "DebugSetLevel");
        DebugSetMute = KernelBaseProxy::GetProcAddress_()(dll, "DebugSetMute");
        Direct3DShaderValidatorCreate9 = KernelBaseProxy::GetProcAddress_()(dll, "Direct3DShaderValidatorCreate9");
        PSGPError = KernelBaseProxy::GetProcAddress_()(dll, "PSGPError");
        PSGPSampleTexture = KernelBaseProxy::GetProcAddress_()(dll, "PSGPSampleTexture");
    }
} d3d9;

IDirect3D9* WINAPI _Direct3DCreate9(UINT SDKVersion)
{
    return D3D9Hooks::Direct3DCreate9_Export(SDKVersion);
}

HRESULT WINAPI _Direct3DCreate9Ex(UINT SDKVersion, IDirect3D9Ex** ppD3D)
{
    return D3D9Hooks::Direct3DCreate9Ex_Export(SDKVersion, ppD3D);
}

IDirect3D9* WINAPI _Direct3DCreate9On12(UINT SDKVersion, void* pOverrideList, UINT NumOverrideEntries)
{
    using PFN = IDirect3D9*(WINAPI*)(UINT, void*, UINT);
    if (d3d9.Direct3DCreate9On12 == nullptr)
        return nullptr;
    return reinterpret_cast<PFN>(d3d9.Direct3DCreate9On12)(SDKVersion, pOverrideList, NumOverrideEntries);
}

HRESULT WINAPI _Direct3DCreate9On12Ex(UINT SDKVersion, void* pOverrideList, UINT NumOverrideEntries,
                                      IDirect3D9Ex** ppD3D)
{
    using PFN = HRESULT(WINAPI*)(UINT, void*, UINT, IDirect3D9Ex**);
    if (d3d9.Direct3DCreate9On12Ex == nullptr)
        return E_NOTIMPL;
    return reinterpret_cast<PFN>(d3d9.Direct3DCreate9On12Ex)(SDKVersion, pOverrideList, NumOverrideEntries, ppD3D);
}

int WINAPI _D3DPERF_BeginEvent(D3DCOLOR col, LPCWSTR wszName)
{
    using PFN = int(WINAPI*)(D3DCOLOR, LPCWSTR);
    return d3d9.D3DPERF_BeginEvent != nullptr ? reinterpret_cast<PFN>(d3d9.D3DPERF_BeginEvent)(col, wszName) : 0;
}

int WINAPI _D3DPERF_EndEvent(void)
{
    using PFN = int(WINAPI*)(void);
    return d3d9.D3DPERF_EndEvent != nullptr ? reinterpret_cast<PFN>(d3d9.D3DPERF_EndEvent)() : 0;
}

DWORD WINAPI _D3DPERF_GetStatus(void)
{
    using PFN = DWORD(WINAPI*)(void);
    return d3d9.D3DPERF_GetStatus != nullptr ? reinterpret_cast<PFN>(d3d9.D3DPERF_GetStatus)() : 0;
}

BOOL WINAPI _D3DPERF_QueryRepeatFrame(void)
{
    using PFN = BOOL(WINAPI*)(void);
    return d3d9.D3DPERF_QueryRepeatFrame != nullptr ? reinterpret_cast<PFN>(d3d9.D3DPERF_QueryRepeatFrame)() : FALSE;
}

void WINAPI _D3DPERF_SetMarker(D3DCOLOR col, LPCWSTR wszName)
{
    using PFN = void(WINAPI*)(D3DCOLOR, LPCWSTR);
    if (d3d9.D3DPERF_SetMarker != nullptr)
        reinterpret_cast<PFN>(d3d9.D3DPERF_SetMarker)(col, wszName);
}

void WINAPI _D3DPERF_SetOptions(DWORD dwOptions)
{
    using PFN = void(WINAPI*)(DWORD);
    if (d3d9.D3DPERF_SetOptions != nullptr)
        reinterpret_cast<PFN>(d3d9.D3DPERF_SetOptions)(dwOptions);
}

void WINAPI _D3DPERF_SetRegion(D3DCOLOR col, LPCWSTR wszName)
{
    using PFN = void(WINAPI*)(D3DCOLOR, LPCWSTR);
    if (d3d9.D3DPERF_SetRegion != nullptr)
        reinterpret_cast<PFN>(d3d9.D3DPERF_SetRegion)(col, wszName);
}

int WINAPI _DebugSetLevel(int level)
{
    using PFN = int(WINAPI*)(int);
    return d3d9.DebugSetLevel != nullptr ? reinterpret_cast<PFN>(d3d9.DebugSetLevel)(level) : 0;
}

void WINAPI _D3D9DebugSetMute(void)
{
    using PFN = void(WINAPI*)(void);
    if (d3d9.DebugSetMute != nullptr)
        reinterpret_cast<PFN>(d3d9.DebugSetMute)();
}

void* WINAPI _Direct3DShaderValidatorCreate9(void)
{
    using PFN = void*(WINAPI*)(void);
    return d3d9.Direct3DShaderValidatorCreate9 != nullptr
               ? reinterpret_cast<PFN>(d3d9.Direct3DShaderValidatorCreate9)()
               : nullptr;
}

void WINAPI _PSGPError(void* pProcessVertices, int error, unsigned count)
{
    using PFN = void(WINAPI*)(void*, int, unsigned);
    if (d3d9.PSGPError != nullptr)
        reinterpret_cast<PFN>(d3d9.PSGPError)(pProcessVertices, error, count);
}

void WINAPI _PSGPSampleTexture(void* pProcessVertices, unsigned coordSet, float (*pCoord)[4], unsigned count,
                               float (*pResult)[4])
{
    using PFN = void(WINAPI*)(void*, unsigned, float (*)[4], unsigned, float (*)[4]);
    if (d3d9.PSGPSampleTexture != nullptr)
        reinterpret_cast<PFN>(d3d9.PSGPSampleTexture)(pProcessVertices, coordSet, pCoord, count, pResult);
}
