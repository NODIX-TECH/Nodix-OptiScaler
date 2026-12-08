#pragma once

#include "SysUtils.h"

struct IDirect3D9;
struct IDirect3D9Ex;

class D3D9Hooks
{
  public:
    static void Init(HMODULE d3d9Mod);
    static void Hook(HMODULE d3d9Mod);
    static void Unhook();

    static IDirect3D9* Direct3DCreate9_Export(UINT SDKVersion);
    static HRESULT Direct3DCreate9Ex_Export(UINT SDKVersion, IDirect3D9Ex** ppD3D);
};
