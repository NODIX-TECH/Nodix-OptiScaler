#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <share.h>

#include "shared_dx9_ipc.h"

namespace
{
using PFN_IsMenuVisible = BOOL(WINAPI*)();
using PFN_ToggleMenu = void(WINAPI*)();
using PFN_GetShortcutKey = int(WINAPI*)();
using PFN_SetBridgeDepth = void(WINAPI*)(ID3D12Resource*, UINT, UINT, BOOL); // NODIX r137 (OptiScaler.dll)
using PFN_SetBridgeColor = void(WINAPI*)(ID3D12Resource*, UINT, UINT);       // NODIX r138j (OptiScaler.dll)
using PFN_CreateDXGIFactory2 = HRESULT(WINAPI*)(UINT, REFIID, void**);
using PFN_D3D12CreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);

FILE* g_logFile = nullptr;

void OpenLog(const std::filesystem::path& gameDir)
{
    const auto p = gameDir / L"NODIX_Host64.log";
    g_logFile = _wfsopen(p.c_str(), L"w", _SH_DENYNO); // readable while the host runs
}

void Log(const char* fmt, ...)
{
    if (g_logFile == nullptr)
        return;

    SYSTEMTIME st {};
    GetLocalTime(&st);
    fprintf(g_logFile, "[%02u:%02u:%02u.%03u] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_logFile, fmt, ap);
    va_end(ap);
    fputc('\n', g_logFile);
    fflush(g_logFile);
}

template <typename T> void SafeRelease(T*& ptr)
{
    if (ptr != nullptr)
    {
        ptr->Release();
        ptr = nullptr;
    }
}

void SafeCloseHandle(HANDLE& h)
{
    if (h != nullptr)
    {
        CloseHandle(h);
        h = nullptr;
    }
}

void TransitionResource(ID3D12GraphicsCommandList* cmd, ID3D12Resource* res, D3D12_RESOURCE_STATES before,
                        D3D12_RESOURCE_STATES after)
{
    if (cmd == nullptr || res == nullptr || before == after)
        return;

    D3D12_RESOURCE_BARRIER b {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    cmd->ResourceBarrier(1, &b);
}

DWORD ParsePidArg()
{
    const wchar_t* cmd = GetCommandLineW();
    if (cmd == nullptr)
        return 0;

    const wchar_t* p = wcsstr(cmd, L"--pid");
    if (p == nullptr)
        return 0;

    p += 5;
    while (*p == L' ' || *p == L'\t' || *p == L'=')
        ++p;

    return static_cast<DWORD>(wcstoul(p, nullptr, 10));
}

std::filesystem::path ResolveGameDir()
{
    wchar_t cwd[MAX_PATH] = {};
    if (GetCurrentDirectoryW(MAX_PATH, cwd) > 0)
    {
        std::filesystem::path d(cwd);
        if (std::filesystem::exists(d / L"OptiScaler.dll"))
            return d;
    }

    wchar_t exePath[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::filesystem::path exeDir = std::filesystem::path(exePath).parent_path();
    if (std::filesystem::exists(exeDir / L"OptiScaler.dll"))
        return exeDir;
    if (std::filesystem::exists(exeDir.parent_path() / L"OptiScaler.dll"))
        return exeDir.parent_path();
    return exeDir;
}

std::atomic<bool> g_menuOpen { false };

LRESULT CALLBACK HostWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == WM_ERASEBKGND)
        return 1;
    if (msg == WM_CLOSE)
        return 0;
    if (msg == WM_NCHITTEST && !g_menuOpen.load(std::memory_order_acquire))
        return HTTRANSPARENT;
    if (msg == WM_MOUSEACTIVATE && !g_menuOpen.load(std::memory_order_acquire))
        return MA_NOACTIVATE;
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void ForceForeground(HWND targetHwnd)
{
    if (targetHwnd == nullptr || !IsWindow(targetHwnd))
        return;

    HWND curFg = GetForegroundWindow();
    if (curFg == targetHwnd)
        return;

    const DWORD curTid = GetCurrentThreadId();
    const DWORD fgTid = curFg != nullptr ? GetWindowThreadProcessId(curFg, nullptr) : 0;
    const DWORD tgtTid = GetWindowThreadProcessId(targetHwnd, nullptr);

    if (fgTid != 0 && fgTid != curTid)
        AttachThreadInput(curTid, fgTid, TRUE);
    if (tgtTid != 0 && tgtTid != curTid && tgtTid != fgTid)
        AttachThreadInput(curTid, tgtTid, TRUE);

    SetForegroundWindow(targetHwnd);
    SetFocus(targetHwnd);

    if (tgtTid != 0 && tgtTid != curTid && tgtTid != fgTid)
        AttachThreadInput(curTid, tgtTid, FALSE);
    if (fgTid != 0 && fgTid != curTid)
        AttachThreadInput(curTid, fgTid, FALSE);
}

void ApplyMenuInputMode(HWND hostHwnd, bool menuOpen)
{
    if (hostHwnd == nullptr || !IsWindow(hostHwnd))
        return;

    LONG_PTR exStyle = GetWindowLongPtrW(hostHwnd, GWL_EXSTYLE);
    if (menuOpen)
    {
        exStyle &= ~(WS_EX_TRANSPARENT | WS_EX_NOACTIVATE);
        exStyle |= (WS_EX_TOOLWINDOW | WS_EX_LAYERED);
    }
    else
    {
        exStyle |= (WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE);
    }
    SetWindowLongPtrW(hostHwnd, GWL_EXSTYLE, exStyle);
    SetWindowPos(hostHwnd, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

struct HostState
{
    NodixDx9Ctrl* ctrl = nullptr;
    HANDLE hCtrlMap = nullptr;
    HANDLE hEvt = nullptr;
    HANDLE hGameProc = nullptr;

    HWND gameHwnd = nullptr;
    HWND hostHwnd = nullptr;

    IDXGIFactory2* factory2 = nullptr;
    ID3D12Device* dx12Device = nullptr;
    ID3D12CommandQueue* dx12Queue = nullptr;
    IDXGISwapChain4* swapChain = nullptr;
    bool tearingSupported = false;

    ID3D12CommandAllocator* allocators[kNodixDx9RingSlots] = {};
    ID3D12GraphicsCommandList* cmdLists[kNodixDx9RingSlots] = {};
    ID3D12Fence* copyFence = nullptr;
    HANDLE copyFenceEvent = nullptr;
    UINT64 copyFenceValue = 0;
    UINT64 slotFenceValues[kNodixDx9RingSlots] = {};

    // SHM ring upload resources
    HANDLE hShmMap = nullptr;
    const BYTE* shmBase = nullptr;
    uint32_t mappedGen = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t rowPitch = 0;
    uint32_t slotBytes = 0;
    ID3D12Resource* uploadBuffers[kNodixDx9RingSlots] = {};
    void* mappedUpload[kNodixDx9RingSlots] = {};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT uploadFootprint {};
    UINT numRows = 0;
    UINT rowSizeInBytes = 0;
    UINT64 uploadBufferSize = 0;

    // Tier-1 optional D3D9Ex shared GPU texture bridge
    bool usingSharedGpu = false;
    uint32_t openedSharedHandle32 = 0;
    ID3D11Device* dx11Device = nullptr;
    ID3D11Device5* dx11Device5 = nullptr;
    ID3D11DeviceContext* dx11Context = nullptr;
    ID3D11DeviceContext4* dx11Context4 = nullptr;
    ID3D11Fence* dx11Fence = nullptr;
    ID3D12Fence* dx12SharedFence = nullptr;
    HANDLE sharedFenceHandle = nullptr;
    UINT64 sharedFenceValue = 1;
    ID3D11Texture2D* openedDx11Tex = nullptr;
    ID3D11Texture2D* ntSharedDx11Tex = nullptr;
    HANDLE ntSharedTexHandle = nullptr;
    ID3D12Resource* openedDx12SharedTex = nullptr;

    UINT slot = 0;
    uint32_t copyFailLogs = 0;

    // The swapchain is the window's size (OptiScaler's menu, ImGui, takes its size and its mouse from the window: with
    // the game's 1024x768 in a 2560x1440 window only part of the menu was drawn and clicks landed elsewhere). The
    // game's picture is drawn into it scaled.
    UINT scW = 0;
    UINT scH = 0;
    ID3D12RootSignature* blitRoot = nullptr;
    ID3D12PipelineState* blitPso = nullptr;
    ID3D12DescriptorHeap* rtvHeap = nullptr;
    ID3D12DescriptorHeap* srvHeap = nullptr;
    UINT rtvStride = 0;
    UINT srvStride = 0;
    ID3D12Resource* frameTex = nullptr; // the game's picture at its own size (SHM route)
    UINT frameW = 0;
    UINT frameH = 0;

    // NODIX r138j: the game's picture at its own size once more, one per slot (left in COMMON), handed to OptiScaler
    // (OptiScaler_SetBridgeColor) beside the depth: DLSS 5 works on the game's own pixels, not on the enlarged picture.
    // A slot is written again only two Presents later; OptiScaler copies it at its Present.
    PFN_SetBridgeColor setBridgeColor = nullptr;
    ID3D12Resource* nativeTex[kNodixDx9RingSlots] = {};
    ID3D12Resource* nativeRetired[kNodixDx9RingSlots] = {};
    UINT nativeW = 0;
    UINT nativeH = 0;
    DXGI_FORMAT nativeFormat = DXGI_FORMAT_UNKNOWN;
    long long nativeHanded = 0;

    // NODIX r137: the game's depth from the 32-bit side (its own ring, NodixFormatDepthName), uploaded per slot and
    // handed to OptiScaler (OptiScaler_SetBridgeDepth) before the Present: DLSS MFG / XeSS MFG / DLSS 5 get it.
    PFN_SetBridgeDepth setBridgeDepth = nullptr;
    HANDLE hDepthMap = nullptr;
    const BYTE* depthBase = nullptr;
    uint32_t depthMappedGen = 0;
    UINT depthW = 0;
    UINT depthH = 0;
    UINT depthPitch = 0;
    UINT depthSlotBytes = 0;
    bool depthInverted = true;
    ID3D12Resource* depthTex[kNodixDx9RingSlots] = {};
    ID3D12Resource* depthUpload[kNodixDx9RingSlots] = {};
    void* depthMapped[kNodixDx9RingSlots] = {};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT depthFootprint {};
    UINT depthTexW = 0;
    UINT depthTexH = 0;
    ID3D12Resource* depthRetired[2 * kNodixDx9RingSlots] = {}; // (the size before: OptiScaler may still read them)
    UINT64 depthRetiredAt = 0;
    UINT64 depthFrames = 0;
    uint32_t depthHanded = 0;
};

// ---- NODIX r137: the game's depth ----
void ReleaseDepthRetired(HostState& s, bool all)
{
    if (!all && s.depthFrames < s.depthRetiredAt + 8)
        return;
    for (auto*& r : s.depthRetired)
        SafeRelease(r);
}

void ReleaseDepth(HostState& s)
{
    if (s.depthBase != nullptr)
    {
        UnmapViewOfFile(s.depthBase);
        s.depthBase = nullptr;
    }
    SafeCloseHandle(s.hDepthMap);
    for (UINT i = 0; i < kNodixDx9RingSlots; ++i)
    {
        if (s.depthUpload[i] != nullptr && s.depthMapped[i] != nullptr)
            s.depthUpload[i]->Unmap(0, nullptr);
        s.depthMapped[i] = nullptr;
        SafeRelease(s.depthUpload[i]);
        SafeRelease(s.depthTex[i]);
    }
    ReleaseDepthRetired(s, true);
    s.depthMappedGen = 0;
    s.depthTexW = s.depthTexH = 0;
}

bool EnsureDepthTargets(HostState& s, UINT w, UINT h)
{
    if (s.depthTex[0] != nullptr && s.depthTexW == w && s.depthTexH == h)
        return true;

    // The ones of the size before are kept a few frames: OptiScaler's work on the last of them may still be running.
    ReleaseDepthRetired(s, true);
    for (UINT i = 0; i < kNodixDx9RingSlots; ++i)
    {
        s.depthRetired[i] = s.depthTex[i];
        s.depthRetired[kNodixDx9RingSlots + i] = s.depthUpload[i];
        if (s.depthUpload[i] != nullptr && s.depthMapped[i] != nullptr)
            s.depthUpload[i]->Unmap(0, nullptr);
        s.depthTex[i] = nullptr;
        s.depthUpload[i] = nullptr;
        s.depthMapped[i] = nullptr;
    }
    s.depthRetiredAt = s.depthFrames;
    s.depthTexW = s.depthTexH = 0;

    D3D12_RESOURCE_DESC td {};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w;
    td.Height = h;
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R16_FLOAT;
    td.SampleDesc.Count = 1;
    td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

    UINT rows = 0;
    UINT64 rowSize = 0, total = 0;
    s.dx12Device->GetCopyableFootprints(&td, 0, 1, 0, &s.depthFootprint, &rows, &rowSize, &total);

    D3D12_HEAP_PROPERTIES def {};
    def.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_HEAP_PROPERTIES up {};
    up.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = total;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    for (UINT i = 0; i < kNodixDx9RingSlots; ++i)
    {
        if (FAILED(s.dx12Device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON,
                                                         nullptr, IID_PPV_ARGS(&s.depthTex[i]))) ||
            FAILED(s.dx12Device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                         nullptr, IID_PPV_ARGS(&s.depthUpload[i]))))
        {
            Log("WARN: the depth textures (%ux%u) could not be made", w, h);
            return false;
        }
        const D3D12_RANGE none { 0, 0 };
        if (FAILED(s.depthUpload[i]->Map(0, &none, &s.depthMapped[i])) || s.depthMapped[i] == nullptr)
            return false;
        s.depthTex[i]->SetName(L"NODIX_Host64 game depth");
    }
    s.depthTexW = w;
    s.depthTexH = h;
    Log("The game's depth goes to Super Motion at %ux%u", w, h);
    return true;
}

// The depth of frame seq (when the 32-bit side sent one) into this slot's texture. True: recorded.
bool RecordDepth(HostState& s, ID3D12GraphicsCommandList* list, LONGLONG seq, UINT slot)
{
    if (s.setBridgeDepth == nullptr || s.ctrl == nullptr)
        return false;
    const uint32_t gen = static_cast<uint32_t>(InterlockedCompareExchange(
        reinterpret_cast<volatile LONG*>(&s.ctrl->depthGeneration), 0, 0));
    if (gen == 0)
        return false;

    if (gen != s.depthMappedGen)
    {
        if (s.depthBase != nullptr)
        {
            UnmapViewOfFile(s.depthBase);
            s.depthBase = nullptr;
        }
        SafeCloseHandle(s.hDepthMap);
        s.depthMappedGen = 0;
        MemoryBarrier();
        const UINT w = s.ctrl->depthWidth, h = s.ctrl->depthHeight;
        const UINT pitch = s.ctrl->depthPitch, slotBytes = s.ctrl->depthSlotBytes;
        if (w == 0 || h == 0 || pitch < w * 2u || slotBytes < pitch * h)
            return false;
        wchar_t name[128] = {};
        NodixFormatDepthName(s.ctrl->gamePid, gen, name, _countof(name));
        s.hDepthMap = OpenFileMappingW(FILE_MAP_READ, FALSE, name);
        if (s.hDepthMap == nullptr)
            return false;
        s.depthBase = static_cast<const BYTE*>(
            MapViewOfFile(s.hDepthMap, FILE_MAP_READ, 0, 0, static_cast<SIZE_T>(slotBytes) * kNodixDx9RingSlots));
        if (s.depthBase == nullptr)
        {
            SafeCloseHandle(s.hDepthMap);
            return false;
        }
        s.depthW = w;
        s.depthH = h;
        s.depthPitch = pitch;
        s.depthSlotBytes = slotBytes;
        s.depthInverted = s.ctrl->depthInverted != 0;
        s.depthMappedGen = gen;
        Log("Bound the game's depth ring %u (%ux%u)", gen, w, h);
    }

    const uint32_t ringSlot = static_cast<uint32_t>(seq % kNodixDx9RingSlots);
    if (InterlockedCompareExchange64(&s.ctrl->depthSeq[ringSlot], 0, 0) != seq)
        return false;
    if (!EnsureDepthTargets(s, s.depthW, s.depthH))
        return false;

    const BYTE* src = s.depthBase + static_cast<size_t>(ringSlot) * s.depthSlotBytes;
    BYTE* dst = static_cast<BYTE*>(s.depthMapped[slot]) + s.depthFootprint.Offset;
    const UINT dstPitch = s.depthFootprint.Footprint.RowPitch;
    const UINT rowBytes = s.depthW * 2u;
    for (UINT y = 0; y < s.depthH; ++y)
        std::memcpy(dst + static_cast<size_t>(y) * dstPitch, src + static_cast<size_t>(y) * s.depthPitch, rowBytes);

    D3D12_TEXTURE_COPY_LOCATION from {};
    from.pResource = s.depthUpload[slot];
    from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    from.PlacedFootprint = s.depthFootprint;
    D3D12_TEXTURE_COPY_LOCATION to {};
    to.pResource = s.depthTex[slot];
    to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    to.SubresourceIndex = 0;
    TransitionResource(list, s.depthTex[slot], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    TransitionResource(list, s.depthTex[slot], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    return true;
}

using PFN_D3DCompile = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const void*, void*, LPCSTR, LPCSTR, UINT, UINT,
                                        ID3DBlob**, ID3DBlob**);
using PFN_D3D12SerializeRootSignature = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION,
                                                         ID3DBlob**, ID3DBlob**);

const char kBlitHlsl[] = R"(
Texture2D src : register(t0);
SamplerState smp : register(s0);
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V VSMain(uint id : SV_VertexID)
{
    V o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
    return o;
}
float4 PSMain(V i) : SV_Target { return float4(src.SampleLevel(smp, i.uv, 0).rgb, 1.0f); }
)";

bool InitBlit(HostState& s, HMODULE hD3d12)
{
    HMODULE hCompiler = LoadLibraryW(L"d3dcompiler_47.dll");
    auto pCompile = hCompiler ? reinterpret_cast<PFN_D3DCompile>(GetProcAddress(hCompiler, "D3DCompile")) : nullptr;
    auto pSerialize = hD3d12 ? reinterpret_cast<PFN_D3D12SerializeRootSignature>(
                                   GetProcAddress(hD3d12, "D3D12SerializeRootSignature"))
                             : nullptr;
    if (pCompile == nullptr || pSerialize == nullptr)
    {
        Log("ERROR: blit: D3DCompile=%p D3D12SerializeRootSignature=%p", reinterpret_cast<void*>(pCompile),
            reinterpret_cast<void*>(pSerialize));
        return false;
    }

    ID3DBlob* vs = nullptr;
    ID3DBlob* ps = nullptr;
    ID3DBlob* err = nullptr;
    if (FAILED(pCompile(kBlitHlsl, sizeof(kBlitHlsl) - 1, "blit", nullptr, nullptr, "VSMain", "vs_5_0", 0, 0, &vs, &err)) ||
        FAILED(pCompile(kBlitHlsl, sizeof(kBlitHlsl) - 1, "blit", nullptr, nullptr, "PSMain", "ps_5_0", 0, 0, &ps, &err)))
    {
        Log("ERROR: blit shaders: %s", err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
        SafeRelease(err);
        SafeRelease(vs);
        SafeRelease(ps);
        return false;
    }

    D3D12_DESCRIPTOR_RANGE range {};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 1;
    D3D12_ROOT_PARAMETER param {};
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    param.DescriptorTable.NumDescriptorRanges = 1;
    param.DescriptorTable.pDescriptorRanges = &range;
    param.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC smp {};
    smp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    smp.AddressU = smp.AddressV = smp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    smp.MaxLOD = D3D12_FLOAT32_MAX;
    smp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rsd {};
    rsd.NumParameters = 1;
    rsd.pParameters = &param;
    rsd.NumStaticSamplers = 1;
    rsd.pStaticSamplers = &smp;
    ID3DBlob* rsBlob = nullptr;
    bool ok = SUCCEEDED(pSerialize(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &err)) &&
              SUCCEEDED(s.dx12Device->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
                                                          IID_PPV_ARGS(&s.blitRoot)));
    SafeRelease(rsBlob);
    SafeRelease(err);

    if (ok)
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd {};
        pd.pRootSignature = s.blitRoot;
        pd.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
        pd.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
        pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pd.SampleMask = UINT_MAX;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.RasterizerState.DepthClipEnable = TRUE;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1;
        pd.RTVFormats[0] = DXGI_FORMAT_B8G8R8A8_UNORM;
        pd.SampleDesc.Count = 1;
        ok = SUCCEEDED(s.dx12Device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&s.blitPso)));
    }
    SafeRelease(vs);
    SafeRelease(ps);

    if (ok)
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd {};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = kNodixDx9RingSlots;
        ok = SUCCEEDED(s.dx12Device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&s.rtvHeap)));
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        ok = ok && SUCCEEDED(s.dx12Device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&s.srvHeap)));
        s.rtvStride = s.dx12Device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        s.srvStride = s.dx12Device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }

    Log(ok ? "Scaled presenter ready (the game's picture drawn at the window's size)" : "ERROR: blit pipeline failed");
    return ok;
}

// NODIX r138j: the per-slot copies of the game's own picture for OptiScaler (see HostState::nativeTex).
void ReleaseNative(HostState& s)
{
    for (UINT i = 0; i < kNodixDx9RingSlots; ++i)
    {
        SafeRelease(s.nativeTex[i]);
        SafeRelease(s.nativeRetired[i]);
    }
    s.nativeW = s.nativeH = 0;
    s.nativeFormat = DXGI_FORMAT_UNKNOWN;
}

bool EnsureNativeTex(HostState& s, UINT w, UINT h, DXGI_FORMAT format)
{
    if (s.nativeTex[0] != nullptr && s.nativeW == w && s.nativeH == h && s.nativeFormat == format)
        return true;
    // (the ones of the size before are kept one more change: OptiScaler's copy of the last may still be running)
    for (UINT i = 0; i < kNodixDx9RingSlots; ++i)
    {
        SafeRelease(s.nativeRetired[i]);
        s.nativeRetired[i] = s.nativeTex[i];
        s.nativeTex[i] = nullptr;
    }
    D3D12_HEAP_PROPERTIES heap {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td {};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w;
    td.Height = h;
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.Format = format;
    td.SampleDesc.Count = 1;
    for (UINT i = 0; i < kNodixDx9RingSlots; ++i)
    {
        if (FAILED(s.dx12Device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON,
                                                         nullptr, IID_PPV_ARGS(&s.nativeTex[i]))))
        {
            s.nativeTex[i] = nullptr;
            for (UINT k = 0; k < kNodixDx9RingSlots; ++k)
                SafeRelease(s.nativeTex[k]);
            s.nativeW = s.nativeH = 0;
            return false;
        }
    }
    s.nativeW = w;
    s.nativeH = h;
    s.nativeFormat = format;
    Log("The game's own picture goes to OptiScaler at %ux%u (format %u)", w, h, static_cast<unsigned>(format));
    return true;
}

// Records the copy of the game's picture (src, in srcState, back to srcState) into this slot's texture (COMMON).
bool RecordNative(HostState& s, ID3D12GraphicsCommandList* list, ID3D12Resource* src, D3D12_RESOURCE_STATES srcState,
                  UINT slot)
{
    if (s.setBridgeColor == nullptr || src == nullptr)
        return false;
    const D3D12_RESOURCE_DESC sd = src->GetDesc();
    if (sd.SampleDesc.Count != 1 || !EnsureNativeTex(s, static_cast<UINT>(sd.Width), sd.Height, sd.Format))
        return false;
    TransitionResource(list, src, srcState, D3D12_RESOURCE_STATE_COPY_SOURCE);
    TransitionResource(list, s.nativeTex[slot], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyResource(s.nativeTex[slot], src);
    TransitionResource(list, s.nativeTex[slot], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    TransitionResource(list, src, D3D12_RESOURCE_STATE_COPY_SOURCE, srcState);
    return true;
}

bool EnsureFrameTex(HostState& s, UINT w, UINT h)
{
    if (s.frameTex != nullptr && s.frameW == w && s.frameH == h)
        return true;
    SafeRelease(s.frameTex);
    D3D12_HEAP_PROPERTIES heap {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td {};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w;
    td.Height = h;
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    if (FAILED(s.dx12Device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &td,
                                                     D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                                     IID_PPV_ARGS(&s.frameTex))))
    {
        s.frameTex = nullptr;
        return false;
    }
    s.frameW = w;
    s.frameH = h;
    return true;
}

// The game's picture (src, PIXEL_SHADER_RESOURCE) drawn over the whole back buffer (PRESENT -> PRESENT).
void DrawScaled(HostState& s, ID3D12GraphicsCommandList* list, ID3D12Resource* src, ID3D12Resource* bb, UINT slot)
{
    D3D12_RESOURCE_DESC bd = bb->GetDesc();

    D3D12_CPU_DESCRIPTOR_HANDLE rtv = s.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += static_cast<SIZE_T>(slot) * s.rtvStride;
    s.dx12Device->CreateRenderTargetView(bb, nullptr, rtv);

    D3D12_CPU_DESCRIPTOR_HANDLE srvCpu = s.srvHeap->GetCPUDescriptorHandleForHeapStart();
    srvCpu.ptr += static_cast<SIZE_T>(slot) * s.srvStride;
    D3D12_SHADER_RESOURCE_VIEW_DESC sd {};
    // NODIX r139: the picture's own format (a DX10/DX11 game's may be RGBA or 10-bit; a DX9 game's is BGRA).
    sd.Format = src->GetDesc().Format;
    switch (sd.Format)
    {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; break;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; break;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS: sd.Format = DXGI_FORMAT_B8G8R8X8_UNORM; break;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: sd.Format = DXGI_FORMAT_R10G10B10A2_UNORM; break;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: sd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; break;
    case DXGI_FORMAT_UNKNOWN: sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; break;
    default: break;
    }
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    s.dx12Device->CreateShaderResourceView(src, &sd, srvCpu);
    D3D12_GPU_DESCRIPTOR_HANDLE srvGpu = s.srvHeap->GetGPUDescriptorHandleForHeapStart();
    srvGpu.ptr += static_cast<UINT64>(slot) * s.srvStride;

    TransitionResource(list, bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12DescriptorHeap* heaps[] = { s.srvHeap };
    list->SetDescriptorHeaps(1, heaps);
    list->SetGraphicsRootSignature(s.blitRoot);
    list->SetPipelineState(s.blitPso);
    list->SetGraphicsRootDescriptorTable(0, srvGpu);
    const D3D12_VIEWPORT vp { 0.0f, 0.0f, static_cast<float>(bd.Width), static_cast<float>(bd.Height), 0.0f, 1.0f };
    const D3D12_RECT sc { 0, 0, static_cast<LONG>(bd.Width), static_cast<LONG>(bd.Height) };
    list->RSSetViewports(1, &vp);
    list->RSSetScissorRects(1, &sc);
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->DrawInstanced(3, 1, 0, 0);
    TransitionResource(list, bb, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
}

bool BlitReady(const HostState& s) { return s.blitPso != nullptr && s.rtvHeap != nullptr && s.srvHeap != nullptr; }

bool WaitForFence(HostState& s, UINT64 val);

// The last picture drawn again into the back buffer about to be shown: with flip-discard the next back buffer holds an
// old frame (or one the frame generator made) - shown as a "real" frame it was generated from, and the picture behind
// the menu broke up.
bool RedrawLastFrame(HostState& s)
{
    if (!BlitReady(s) || s.swapChain == nullptr)
        return false;
    ID3D12Resource* src = nullptr;
    D3D12_RESOURCE_STATES srcState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    if (s.usingSharedGpu && s.openedDx12SharedTex != nullptr)
    {
        src = s.openedDx12SharedTex;
        srcState = D3D12_RESOURCE_STATE_COMMON;
    }
    else if (s.frameTex != nullptr)
        src = s.frameTex;
    if (src == nullptr)
        return false;

    const UINT slot = s.slot;
    if (!WaitForFence(s, s.slotFenceValues[slot]))
        return false;
    auto* alloc = s.allocators[slot];
    auto* list = s.cmdLists[slot];
    if (FAILED(alloc->Reset()) || FAILED(list->Reset(alloc, nullptr)))
        return false;
    ID3D12Resource* bb = nullptr;
    if (FAILED(s.swapChain->GetBuffer(s.swapChain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&bb))) || bb == nullptr)
    {
        list->Close();
        return false;
    }
    TransitionResource(list, src, srcState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    DrawScaled(s, list, src, bb, slot);
    TransitionResource(list, src, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, srcState);
    bb->Release();
    if (FAILED(list->Close()))
        return false;
    ID3D12CommandList* cmds[] = { list };
    s.dx12Queue->ExecuteCommandLists(1, cmds);
    const UINT64 fenceVal = ++s.copyFenceValue;
    if (FAILED(s.dx12Queue->Signal(s.copyFence, fenceVal)))
        return false;
    s.slotFenceValues[slot] = fenceVal;
    s.slot = (slot + 1) % kNodixDx9RingSlots;
    return true;
}

bool WaitForFence(HostState& s, UINT64 val)
{
    if (val == 0 || s.copyFence == nullptr)
        return true;
    if (s.copyFence->GetCompletedValue() >= val)
        return true;
    if (s.copyFenceEvent == nullptr || FAILED(s.copyFence->SetEventOnCompletion(val, s.copyFenceEvent)))
        return false;
    return WaitForSingleObject(s.copyFenceEvent, 5000) == WAIT_OBJECT_0;
}

void WaitForAllIdle(HostState& s)
{
    UINT64 maxVal = s.copyFenceValue;
    for (UINT i = 0; i < kNodixDx9RingSlots; ++i)
        maxVal = (std::max)(maxVal, s.slotFenceValues[i]);
    WaitForFence(s, maxVal);
}

void ReleaseUploadRing(HostState& s)
{
    for (UINT i = 0; i < kNodixDx9RingSlots; ++i)
    {
        if (s.uploadBuffers[i] != nullptr)
        {
            s.uploadBuffers[i]->Unmap(0, nullptr);
            s.mappedUpload[i] = nullptr;
        }
        SafeRelease(s.uploadBuffers[i]);
        s.slotFenceValues[i] = 0;
    }
    if (s.shmBase != nullptr)
    {
        UnmapViewOfFile(s.shmBase);
        s.shmBase = nullptr;
    }
    SafeCloseHandle(s.hShmMap);
}

void ReleaseSharedGpuResources(HostState& s)
{
    SafeRelease(s.openedDx12SharedTex);
    SafeCloseHandle(s.ntSharedTexHandle);
    SafeRelease(s.ntSharedDx11Tex);
    SafeRelease(s.openedDx11Tex);
    s.usingSharedGpu = false;
    s.openedSharedHandle32 = 0;
}

bool TryInitSharedGpu(HostState& s, uint32_t handle32, uint32_t w, uint32_t h)
{
    if (handle32 == 0 || s.dx12Device == nullptr)
        return false;

    ReleaseSharedGpuResources(s);

    if (s.dx11Device == nullptr)
    {
        wchar_t sysDir[MAX_PATH] = {};
        GetSystemDirectoryW(sysDir, MAX_PATH);
        const std::wstring d3d11Path = std::wstring(sysDir) + L"\\d3d11.dll";
        HMODULE hD3d11 = LoadLibraryW(d3d11Path.c_str());
        if (hD3d11 == nullptr)
            return false;

        auto pCreate11 = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(GetProcAddress(hD3d11, "D3D11CreateDevice"));
        if (pCreate11 == nullptr)
            return false;

        IDXGIAdapter* matchAdapter = nullptr;
        if (s.factory2 != nullptr)
        {
            const LUID luid = s.dx12Device->GetAdapterLuid();
            IDXGIAdapter1* ad1 = nullptr;
            for (UINT i = 0; s.factory2->EnumAdapters1(i, &ad1) != DXGI_ERROR_NOT_FOUND; ++i)
            {
                DXGI_ADAPTER_DESC1 desc {};
                if (SUCCEEDED(ad1->GetDesc1(&desc)) && memcmp(&desc.AdapterLuid, &luid, sizeof(LUID)) == 0)
                {
                    matchAdapter = ad1;
                    break;
                }
                ad1->Release();
            }
        }

        const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
        D3D_FEATURE_LEVEL chosen = D3D_FEATURE_LEVEL_11_0;
        const HRESULT hr11 = pCreate11(matchAdapter, matchAdapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
                                       nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &s.dx11Device, &chosen, &s.dx11Context);
        if (matchAdapter != nullptr)
            matchAdapter->Release();
        if (FAILED(hr11) || s.dx11Device == nullptr || s.dx11Context == nullptr)
        {
            SafeRelease(s.dx11Context);
            SafeRelease(s.dx11Device);
            return false;
        }

        if (FAILED(s.dx11Device->QueryInterface(IID_PPV_ARGS(&s.dx11Device5))) ||
            FAILED(s.dx11Context->QueryInterface(IID_PPV_ARGS(&s.dx11Context4))) ||
            FAILED(s.dx11Device5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&s.dx11Fence))) ||
            FAILED(s.dx11Fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &s.sharedFenceHandle)) ||
            FAILED(s.dx12Device->OpenSharedHandle(s.sharedFenceHandle, IID_PPV_ARGS(&s.dx12SharedFence))))
        {
            SafeRelease(s.dx12SharedFence);
            SafeCloseHandle(s.sharedFenceHandle);
            SafeRelease(s.dx11Fence);
            SafeRelease(s.dx11Context4);
            SafeRelease(s.dx11Device5);
            SafeRelease(s.dx11Context);
            SafeRelease(s.dx11Device);
            return false;
        }
    }

    HANDLE kmtHandle = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(handle32));
    if (FAILED(s.dx11Device->OpenSharedResource(kmtHandle, IID_PPV_ARGS(&s.openedDx11Tex))) || s.openedDx11Tex == nullptr)
        return false;

    D3D11_TEXTURE2D_DESC td {};
    s.openedDx11Tex->GetDesc(&td);
    td.Width = w;
    td.Height = h;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.CPUAccessFlags = 0;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.SampleDesc.Count = 1;
    td.SampleDesc.Quality = 0;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

    if (FAILED(s.dx11Device->CreateTexture2D(&td, nullptr, &s.ntSharedDx11Tex)) || s.ntSharedDx11Tex == nullptr)
    {
        ReleaseSharedGpuResources(s);
        return false;
    }

    IDXGIResource1* res1 = nullptr;
    if (FAILED(s.ntSharedDx11Tex->QueryInterface(IID_PPV_ARGS(&res1))) || res1 == nullptr ||
        FAILED(res1->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ, nullptr, &s.ntSharedTexHandle)))
    {
        SafeRelease(res1);
        ReleaseSharedGpuResources(s);
        return false;
    }
    SafeRelease(res1);

    if (FAILED(s.dx12Device->OpenSharedHandle(s.ntSharedTexHandle, IID_PPV_ARGS(&s.openedDx12SharedTex))) ||
        s.openedDx12SharedTex == nullptr)
    {
        ReleaseSharedGpuResources(s);
        return false;
    }

    s.usingSharedGpu = true;
    s.openedSharedHandle32 = handle32;
    Log("Shared GPU texture -> D3D12 bridge initialized (%ux%u, format %u, handle=0x%08X)", w, h, static_cast<unsigned>(td.Format), handle32);
    return true;
}

bool RebindTransfer(HostState& s)
{
    WaitForAllIdle(s);
    ReleaseUploadRing(s);
    ReleaseSharedGpuResources(s);

    const uint32_t w = s.ctrl->width;
    const uint32_t h = s.ctrl->height;
    const uint32_t gen = s.ctrl->shmGeneration;
    const uint32_t handle32 = s.ctrl->sharedTexHandle32;

    if (w == 0 || h == 0)
        return false;

    // (Without the scaled presenter the swapchain still follows the game's size, as before.)
    if (!BlitReady(s) && s.width != 0 && (s.width != w || s.height != h) && s.swapChain != nullptr)
    {
        DXGI_SWAP_CHAIN_DESC1 cur {};
        UINT flags = s.tearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;
        if (SUCCEEDED(s.swapChain->GetDesc1(&cur)))
            flags = cur.Flags;

        const HRESULT rhr = s.swapChain->ResizeBuffers(0, w, h, DXGI_FORMAT_B8G8R8A8_UNORM, flags);
        if (FAILED(rhr))
            Log("WARN: ResizeBuffers(%ux%u) failed: 0x%08X", w, h, static_cast<unsigned>(rhr));
    }

    s.width = w;
    s.height = h;
    s.rowPitch = s.ctrl->rowPitch;
    {
        // the game's own resolution, for OptiScaler's engine (DLSS 5's network works at it)
        wchar_t size[32] = {};
        _snwprintf_s(size, _countof(size), _TRUNCATE, L"%ux%u", w, h);
        SetEnvironmentVariableW(L"NODIX_DX9_SOURCE", size);
    }
    s.slotBytes = s.ctrl->slotBytes;
    s.mappedGen = gen;

    if (handle32 != 0)
    {
        if (TryInitSharedGpu(s, handle32, w, h))
            return true;

        Log("WARN: Shared GPU open failed for handle 0x%08X; requesting SHM fallback", handle32);
        InterlockedExchange(&s.ctrl->fallbackToShm, 1);
        return false;
    }

    wchar_t shmName[128] = {};
    NodixFormatShmName(s.ctrl->gamePid, gen, shmName, _countof(shmName));
    const SIZE_T totalBytes = static_cast<SIZE_T>(s.slotBytes) * kNodixDx9RingSlots;

    s.hShmMap = OpenFileMappingW(FILE_MAP_READ, FALSE, shmName);
    if (s.hShmMap == nullptr)
    {
        Log("WARN: OpenFileMappingW(%ls) failed (err=%lu)", shmName, GetLastError());
        return false;
    }

    s.shmBase = static_cast<const BYTE*>(MapViewOfFile(s.hShmMap, FILE_MAP_READ, 0, 0, totalBytes));
    if (s.shmBase == nullptr)
    {
        Log("WARN: MapViewOfFile(%ls) failed (err=%lu)", shmName, GetLastError());
        SafeCloseHandle(s.hShmMap);
        return false;
    }

    D3D12_RESOURCE_DESC texDesc {};
    texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texDesc.Width = w;
    texDesc.Height = h;
    texDesc.DepthOrArraySize = 1;
    texDesc.MipLevels = 1;
    texDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    texDesc.SampleDesc.Count = 1;
    texDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

    SIZE_T rowSize = 0;
    s.dx12Device->GetCopyableFootprints(&texDesc, 0, 1, 0, &s.uploadFootprint, &s.numRows, &rowSize, &s.uploadBufferSize);
    s.rowSizeInBytes = static_cast<UINT>(rowSize);

    D3D12_HEAP_PROPERTIES heap {};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;

    D3D12_RESOURCE_DESC bufDesc {};
    bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufDesc.Width = s.uploadBufferSize;
    bufDesc.Height = 1;
    bufDesc.DepthOrArraySize = 1;
    bufDesc.MipLevels = 1;
    bufDesc.SampleDesc.Count = 1;
    bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    for (UINT i = 0; i < kNodixDx9RingSlots; ++i)
    {
        if (FAILED(s.dx12Device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bufDesc,
                                                         D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                         IID_PPV_ARGS(&s.uploadBuffers[i]))) ||
            s.uploadBuffers[i] == nullptr)
        {
            Log("ERROR: CreateCommittedResource upload buffer failed");
            return false;
        }
        const D3D12_RANGE rr { 0, 0 };
        if (FAILED(s.uploadBuffers[i]->Map(0, &rr, &s.mappedUpload[i])) || s.mappedUpload[i] == nullptr)
            return false;
    }

    Log("Bound SHM ring gen=%u (%ux%u, uploadBuf=%llu bytes)", gen, w, h, s.uploadBufferSize);
    return true;
}

bool CopyLatestFrameToSwapChain(HostState& s, LONGLONG seq)
{
    auto logCopyFail = [&](const char* step, HRESULT hr) {
        if (s.copyFailLogs < 5)
        {
            ++s.copyFailLogs;
            Log("WARN: CopyLatestFrameToSwapChain %s failed (seq=%lld, hr=0x%08X)", step, seq,
                static_cast<unsigned>(hr));
        }
    };

    if (s.swapChain == nullptr)
    {
        logCopyFail("swapChain_null", E_POINTER);
        return false;
    }

    const UINT slot = s.slot;
    if (!WaitForFence(s, s.slotFenceValues[slot]))
    {
        logCopyFail("WaitForFence", E_FAIL);
        return false;
    }

    auto* alloc = s.allocators[slot];
    auto* list = s.cmdLists[slot];
    HRESULT hr = alloc->Reset();
    if (FAILED(hr))
    {
        logCopyFail("Allocator::Reset", hr);
        return false;
    }

    hr = list->Reset(alloc, nullptr);
    if (FAILED(hr))
    {
        logCopyFail("CmdList::Reset", hr);
        return false;
    }

    const UINT bbIdx = s.swapChain->GetCurrentBackBufferIndex();
    ID3D12Resource* bb = nullptr;
    hr = s.swapChain->GetBuffer(bbIdx, IID_PPV_ARGS(&bb));
    if (FAILED(hr) || bb == nullptr)
    {
        logCopyFail("SwapChain::GetBuffer", hr);
        list->Close();
        return false;
    }

    bool nativeRecorded = false; // NODIX r138j (OptiScaler_SetBridgeColor)
    if (s.usingSharedGpu && s.openedDx12SharedTex != nullptr && s.dx11Context4 != nullptr)
    {
        s.dx11Context4->CopyResource(s.ntSharedDx11Tex, s.openedDx11Tex);
        const UINT64 fVal = s.sharedFenceValue++;
        s.dx11Context4->Signal(s.dx11Fence, fVal);
        s.dx11Context4->Flush();
        s.dx12Queue->Wait(s.dx12SharedFence, fVal);

        if (BlitReady(s))
        {
            TransitionResource(list, s.openedDx12SharedTex, D3D12_RESOURCE_STATE_COMMON,
                               D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            DrawScaled(s, list, s.openedDx12SharedTex, bb, slot);
            TransitionResource(list, s.openedDx12SharedTex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                               D3D12_RESOURCE_STATE_COMMON);
            nativeRecorded = RecordNative(s, list, s.openedDx12SharedTex, D3D12_RESOURCE_STATE_COMMON, slot); // r138j
        }
        else
        {
            TransitionResource(list, s.openedDx12SharedTex, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            TransitionResource(list, bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
            list->CopyResource(bb, s.openedDx12SharedTex);
            TransitionResource(list, bb, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
            TransitionResource(list, s.openedDx12SharedTex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        }
    }
    else if (s.shmBase != nullptr && s.mappedUpload[slot] != nullptr && s.slotBytes > 0)
    {
        const uint32_t ringSlot = static_cast<uint32_t>(seq % kNodixDx9RingSlots);
        const BYTE* src = s.shmBase + static_cast<size_t>(ringSlot) * s.slotBytes;
        BYTE* dst = static_cast<BYTE*>(s.mappedUpload[slot]) + s.uploadFootprint.Offset;

        const UINT srcPitch = s.rowPitch;
        const UINT dstPitch = s.uploadFootprint.Footprint.RowPitch;
        const UINT copyBytes = (std::min)(s.rowSizeInBytes, (std::min)(srcPitch, dstPitch));
        const UINT rows = (std::min)(s.numRows, s.height);

        if (srcPitch == dstPitch && srcPitch == copyBytes)
        {
            std::memcpy(dst, src, static_cast<size_t>(copyBytes) * rows);
        }
        else
        {
            for (UINT y = 0; y < rows; ++y)
                std::memcpy(dst + static_cast<size_t>(y) * dstPitch, src + static_cast<size_t>(y) * srcPitch, copyBytes);
        }

        D3D12_TEXTURE_COPY_LOCATION srcLoc {};
        srcLoc.pResource = s.uploadBuffers[slot];
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        srcLoc.PlacedFootprint = s.uploadFootprint;

        D3D12_TEXTURE_COPY_LOCATION dstLoc {};
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dstLoc.SubresourceIndex = 0;

        if (BlitReady(s) && EnsureFrameTex(s, s.width, s.height))
        {
            // the game's picture at its own size, then drawn scaled over the window-sized back buffer
            dstLoc.pResource = s.frameTex;
            TransitionResource(list, s.frameTex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
            TransitionResource(list, s.frameTex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            DrawScaled(s, list, s.frameTex, bb, slot);
            nativeRecorded = RecordNative(s, list, s.frameTex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, slot); // r138j
        }
        else
        {
            dstLoc.pResource = bb;
            TransitionResource(list, bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
            list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
            TransitionResource(list, bb, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
        }
    }
    else
    {
        logCopyFail("no_frame_source", E_FAIL);
        bb->Release();
        list->Close();
        return false;
    }

    bb->Release();
    ++s.depthFrames;
    ReleaseDepthRetired(s, false);
    const bool depthRecorded = RecordDepth(s, list, seq, slot); // NODIX r137
    hr = list->Close();
    if (FAILED(hr))
    {
        logCopyFail("CmdList::Close", hr);
        return false;
    }

    ID3D12CommandList* cmds[] = { list };
    s.dx12Queue->ExecuteCommandLists(1, cmds);
    if (depthRecorded)
    {
        // (OptiScaler takes it at this Present: its work on it goes after this list on the GPU)
        s.setBridgeDepth(s.depthTex[slot], s.depthTexW, s.depthTexH, s.depthInverted ? TRUE : FALSE);
        if (++s.depthHanded == 1)
            Log("First game depth handed to OptiScaler (seq=%lld)", seq);
    }
    if (nativeRecorded) // NODIX r138j
    {
        s.setBridgeColor(s.nativeTex[slot], s.nativeW, s.nativeH);
        if (++s.nativeHanded == 1)
            Log("First game picture at its own size handed to OptiScaler (seq=%lld)", seq);
    }
    const UINT64 fenceVal = ++s.copyFenceValue;
    hr = s.dx12Queue->Signal(s.copyFence, fenceVal);
    if (FAILED(hr))
    {
        logCopyFail("CmdQueue::Signal", hr);
        return false;
    }
    s.slotFenceValues[slot] = fenceVal;
    s.slot = (slot + 1) % kNodixDx9RingSlots;
    return true;
}

struct WindowPlacementCache
{
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
    bool visible = false;
    bool topmost = false;
    bool valid = false;
    bool loggedReveal = false;
};

bool IsForegroundGameOrHost(HWND fg, HWND gameHwnd, HWND hostHwnd, DWORD gamePid)
{
    if (fg == nullptr)
        return false;
    if (fg == gameHwnd || fg == hostHwnd)
        return true;

    DWORD fgPid = 0;
    GetWindowThreadProcessId(fg, &fgPid);
    return (gamePid != 0 && fgPid == gamePid);
}

bool IsWindowAbove(HWND candidateAbove, HWND refWnd)
{
    if (candidateAbove == nullptr || refWnd == nullptr || candidateAbove == refWnd)
        return false;

    HWND w = GetWindow(refWnd, GW_HWNDPREV);
    for (int step = 0; w != nullptr && step < 16; ++step, w = GetWindow(w, GW_HWNDPREV))
    {
        if (w == candidateAbove)
            return true;
    }
    return false;
}

void SyncWindowPlacement(HWND gameHwnd, HWND hostHwnd, DWORD gamePid, bool menuOpen, bool hasPresentedFrame,
                         WindowPlacementCache& cache)
{
    if (!IsWindow(gameHwnd) || !IsWindow(hostHwnd))
        return;

    const bool active = IsForegroundGameOrHost(GetForegroundWindow(), gameHwnd, hostHwnd, gamePid);
    const bool shouldHide =
        (!hasPresentedFrame && !menuOpen) || IsIconic(gameHwnd) || !IsWindowVisible(gameHwnd) || (!active && !menuOpen);
    if (shouldHide)
    {
        if (IsWindowVisible(hostHwnd) || cache.visible)
            ShowWindow(hostHwnd, SW_HIDE);
        cache.visible = false;
        return;
    }

    RECT rc {};
    if (!GetClientRect(gameHwnd, &rc))
        return;

    POINT tl { rc.left, rc.top };
    ClientToScreen(gameHwnd, &tl);
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0)
    {
        if (IsWindowVisible(hostHwnd) || cache.visible)
            ShowWindow(hostHwnd, SW_HIDE);
        cache.visible = false;
        return;
    }

    const bool wantTopmost = active || menuOpen;
    const bool curVisible = IsWindowVisible(hostHwnd) != FALSE;
    const bool changed = !cache.valid || !cache.visible || !curVisible || cache.x != tl.x || cache.y != tl.y ||
                         cache.w != w || cache.h != h || cache.topmost != wantTopmost;
    if (!changed)
    {
        if (cache.visible && cache.topmost && IsWindowAbove(gameHwnd, hostHwnd))
            SetWindowPos(hostHwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        return;
    }

    const HWND zInsert = wantTopmost ? HWND_TOPMOST : HWND_NOTOPMOST;
    UINT flags = SWP_NOACTIVATE;
    if (!curVisible)
        flags |= SWP_SHOWWINDOW;

    SetWindowPos(hostHwnd, zInsert, tl.x, tl.y, w, h, flags);

    cache.x = tl.x;
    cache.y = tl.y;
    cache.w = w;
    cache.h = h;
    cache.visible = true;
    cache.topmost = wantTopmost;
    cache.valid = true;

    if (!cache.loggedReveal)
    {
        cache.loggedReveal = true;
        Log("Revealed host overlay window (%d,%d %dx%d, menu=%d)", tl.x, tl.y, w, h, menuOpen ? 1 : 0);
    }
}

HRESULT PresentHostSwapChain(IDXGISwapChain4* sc, UINT syncInterval, bool tearingSupported, UINT extraFlags)
{
    const UINT pFlags = ((syncInterval == 0 && tearingSupported) ? DXGI_PRESENT_ALLOW_TEARING : 0u) | extraFlags;
    HRESULT hr = sc->Present(syncInterval, pFlags);
    if (FAILED(hr) && (pFlags & DXGI_PRESENT_ALLOW_TEARING) != 0)
        hr = sc->Present(syncInterval, pFlags & ~DXGI_PRESENT_ALLOW_TEARING);
    return hr;
}
} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, LPWSTR, int)
{
    const DWORD gamePid = ParsePidArg();
    const std::filesystem::path gameDir = ResolveGameDir();
    OpenLog(gameDir);

    if (gamePid == 0)
    {
        Log("ERROR: Missing --pid argument");
        return 1;
    }

    Log("Starting NODIX_Host64 for pid=%lu, gameDir=%ls", static_cast<unsigned long>(gamePid),
        gameDir.wstring().c_str());

    HostState s {};
    s.hGameProc = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, gamePid);
    if (s.hGameProc == nullptr)
        s.hGameProc = OpenProcess(SYNCHRONIZE, FALSE, gamePid);
    if (s.hGameProc == nullptr)
    {
        Log("ERROR: OpenProcess(%lu) failed (err=%lu)", static_cast<unsigned long>(gamePid), GetLastError());
        return 1;
    }

    wchar_t ctrlName[128] = {};
    wchar_t evtName[128] = {};
    NodixFormatCtrlName(gamePid, ctrlName, _countof(ctrlName));
    NodixFormatEventName(gamePid, evtName, _countof(evtName));

    s.hCtrlMap = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, ctrlName);
    s.hEvt = OpenEventW(SYNCHRONIZE, FALSE, evtName);
    if (s.hCtrlMap == nullptr || s.hEvt == nullptr)
    {
        Log("ERROR: Failed to open IPC objects (err=%lu)", GetLastError());
        SafeCloseHandle(s.hEvt);
        SafeCloseHandle(s.hCtrlMap);
        SafeCloseHandle(s.hGameProc);
        return 1;
    }

    s.ctrl = static_cast<NodixDx9Ctrl*>(MapViewOfFile(s.hCtrlMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(NodixDx9Ctrl)));
    if (s.ctrl == nullptr || s.ctrl->magic != kNodixDx9IpcMagic || s.ctrl->version != kNodixDx9IpcVersion)
    {
        Log("ERROR: Invalid control block");
        if (s.ctrl != nullptr)
            UnmapViewOfFile(s.ctrl);
        SafeCloseHandle(s.hEvt);
        SafeCloseHandle(s.hCtrlMap);
        SafeCloseHandle(s.hGameProc);
        return 1;
    }

    s.ctrl->hostPid = GetCurrentProcessId();
    s.gameHwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(s.ctrl->gameHwnd));
    {
        RECT initRc {};
        POINT initTl {};
        GetClientRect(s.gameHwnd, &initRc);
        ClientToScreen(s.gameHwnd, &initTl);
        const LONG_PTR gStyle = GetWindowLongPtrW(s.gameHwnd, GWL_STYLE);
        const LONG_PTR gExStyle = GetWindowLongPtrW(s.gameHwnd, GWL_EXSTYLE);
        Log("Initial gameHwnd=0x%p valid=%d visible=%d style=0x%08lX exStyle=0x%08lX client=(%ldx%ld at %ld,%ld)",
            static_cast<void*>(s.gameHwnd), IsWindow(s.gameHwnd) ? 1 : 0, IsWindowVisible(s.gameHwnd) ? 1 : 0,
            static_cast<unsigned long>(gStyle), static_cast<unsigned long>(gExStyle), initRc.right - initRc.left,
            initRc.bottom - initRc.top, initTl.x, initTl.y);
    }

    // Set host mode hints before loading OptiScaler.dll
    SetEnvironmentVariableW(L"NODIX_HOST_MODE", L"DX9_X86");
    if (s.ctrl->gameExe[0] != L'\0')
        SetEnvironmentVariableW(L"NODIX_HOST_GAME_EXE", s.ctrl->gameExe);

    // 1) Load OptiScaler.dll FIRST so its LibraryLoadHooks intercept DXGI & D3D12
    const auto optiPath = gameDir / L"OptiScaler.dll";
    HMODULE hOpti = LoadLibraryW(optiPath.c_str());
    if (hOpti == nullptr)
    {
        Log("ERROR: Failed to load %ls (err=%lu)", optiPath.wstring().c_str(), GetLastError());
        return 1;
    }

    auto pIsMenuVisible = reinterpret_cast<PFN_IsMenuVisible>(GetProcAddress(hOpti, "OptiScaler_IsMenuVisible"));
    auto pToggleMenu = reinterpret_cast<PFN_ToggleMenu>(GetProcAddress(hOpti, "OptiScaler_ToggleMenu"));
    auto pGetShortcutKey = reinterpret_cast<PFN_GetShortcutKey>(GetProcAddress(hOpti, "OptiScaler_GetShortcutKey"));
    s.setBridgeDepth = reinterpret_cast<PFN_SetBridgeDepth>(GetProcAddress(hOpti, "OptiScaler_SetBridgeDepth"));
    s.setBridgeColor = reinterpret_cast<PFN_SetBridgeColor>(GetProcAddress(hOpti, "OptiScaler_SetBridgeColor")); // r138j
    Log("OptiScaler takes the game's own picture: %s", s.setBridgeColor != nullptr ? "yes" : "no (an older OptiScaler.dll)");
    Log("OptiScaler takes the game's depth: %s", s.setBridgeDepth != nullptr ? "yes" : "no (an older OptiScaler.dll)");
    Log("Loaded OptiScaler.dll (exports: vis=%p, toggle=%p, key=%p)", static_cast<void*>(pIsMenuVisible),
        static_cast<void*>(pToggleMenu), static_cast<void*>(pGetShortcutKey));

    // 2) Load System32 dxgi.dll & d3d12.dll explicitly to bypass any proxy in game dir while triggering OptiScaler hooks
    wchar_t sysDir[MAX_PATH] = {};
    GetSystemDirectoryW(sysDir, MAX_PATH);
    const std::wstring sysDxgiPath = std::wstring(sysDir) + L"\\dxgi.dll";
    const std::wstring sysD3d12Path = std::wstring(sysDir) + L"\\d3d12.dll";

    HMODULE hDxgi = LoadLibraryW(sysDxgiPath.c_str());
    HMODULE hD3d12 = LoadLibraryW(sysD3d12Path.c_str());
    auto pCreateDXGIFactory2 =
        hDxgi != nullptr ? reinterpret_cast<PFN_CreateDXGIFactory2>(GetProcAddress(hDxgi, "CreateDXGIFactory2")) : nullptr;
    auto pD3D12CreateDevice =
        hD3d12 != nullptr ? reinterpret_cast<PFN_D3D12CreateDevice>(GetProcAddress(hD3d12, "D3D12CreateDevice")) : nullptr;
    if (pCreateDXGIFactory2 == nullptr || pD3D12CreateDevice == nullptr)
    {
        Log("ERROR: Failed to resolve DXGI/D3D12 entrypoints (dxgi=%p, d3d12=%p)", static_cast<void*>(hDxgi),
            static_cast<void*>(hD3d12));
        return 1;
    }

    WNDCLASSEXW wc {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = HostWndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = L"NODIX_DX12_PresenterWindow";
    RegisterClassExW(&wc);

    RECT clientRc {};
    GetClientRect(s.gameHwnd, &clientRc);
    POINT tl { clientRc.left, clientRc.top };
    ClientToScreen(s.gameHwnd, &tl);
    int winW = clientRc.right - clientRc.left;
    int winH = clientRc.bottom - clientRc.top;
    if (winW <= 0)
        winW = static_cast<int>(s.ctrl->width);
    if (winH <= 0)
        winH = static_cast<int>(s.ctrl->height);

    s.hostHwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName, L"NODIX Super Motion Presenter",
                                 WS_POPUP, tl.x, tl.y, winW, winH, nullptr, nullptr, hInstance, nullptr);
    if (s.hostHwnd == nullptr)
    {
        Log("ERROR: CreateWindowExW(hostHwnd) failed (err=%lu)", GetLastError());
        return 1;
    }

    if (FAILED(pCreateDXGIFactory2(0, IID_PPV_ARGS(&s.factory2))) || s.factory2 == nullptr)
    {
        Log("ERROR: CreateDXGIFactory2 failed");
        return 1;
    }

    if (FAILED(pD3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&s.dx12Device))) ||
        s.dx12Device == nullptr)
    {
        Log("ERROR: D3D12CreateDevice failed");
        return 1;
    }

    D3D12_COMMAND_QUEUE_DESC qd {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(s.dx12Device->CreateCommandQueue(&qd, IID_PPV_ARGS(&s.dx12Queue))) || s.dx12Queue == nullptr)
    {
        Log("ERROR: CreateCommandQueue failed");
        return 1;
    }

    for (UINT i = 0; i < kNodixDx9RingSlots; ++i)
    {
        if (FAILED(s.dx12Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocators[i]))) ||
            FAILED(s.dx12Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s.allocators[i], nullptr,
                                                   IID_PPV_ARGS(&s.cmdLists[i]))))
        {
            Log("ERROR: Failed to create DX12 command allocator/list");
            return 1;
        }
        s.cmdLists[i]->Close();
    }

    if (FAILED(s.dx12Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s.copyFence))))
    {
        Log("ERROR: CreateFence failed");
        return 1;
    }
    s.copyFenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    InitBlit(s, hD3d12);

    IDXGIFactory5* f5 = nullptr;
    if (SUCCEEDED(s.factory2->QueryInterface(IID_PPV_ARGS(&f5))) && f5 != nullptr)
    {
        BOOL tear = FALSE;
        if (SUCCEEDED(f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tear, sizeof(tear))))
            s.tearingSupported = (tear == TRUE);
        f5->Release();
    }

    s.factory2->MakeWindowAssociation(s.hostHwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);

    DXGI_SWAP_CHAIN_DESC1 scDesc {};
    // the window's size when the scaled presenter is ready (the menu's size and mouse are the window's), else the game's
    scDesc.Width = (std::max)(BlitReady(s) ? static_cast<uint32_t>(winW) : s.ctrl->width, 64u);
    scDesc.Height = (std::max)(BlitReady(s) ? static_cast<uint32_t>(winH) : s.ctrl->height, 64u);
    s.scW = scDesc.Width;
    s.scH = scDesc.Height;
    scDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scDesc.SampleDesc.Count = 1;
    scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scDesc.BufferCount = 3;
    scDesc.Scaling = DXGI_SCALING_STRETCH;
    scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scDesc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    scDesc.Flags = s.tearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;

    DXGI_SWAP_CHAIN_FULLSCREEN_DESC fsDesc {};
    fsDesc.Windowed = TRUE;

    IDXGISwapChain1* sc1 = nullptr;
    const HRESULT scHr = s.factory2->CreateSwapChainForHwnd(s.dx12Queue, s.hostHwnd, &scDesc, &fsDesc, nullptr, &sc1);
    if (FAILED(scHr) || sc1 == nullptr)
    {
        Log("ERROR: CreateSwapChainForHwnd failed (hr=0x%08X)", static_cast<unsigned>(scHr));
        return 1;
    }
    sc1->QueryInterface(IID_PPV_ARGS(&s.swapChain));
    sc1->Release();
    if (s.swapChain == nullptr)
    {
        Log("ERROR: QueryInterface(IDXGISwapChain4) failed");
        return 1;
    }

    // Keep hostHwnd hidden until frame #1 is presented or menu is opened
    SetWindowLongPtrW(s.hostHwnd, GWL_EXSTYLE,
                      WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE);
    SetLayeredWindowAttributes(s.hostHwnd, 0, 255, LWA_ALPHA);
    SetWindowPos(s.hostHwnd, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);

    RebindTransfer(s);
    InterlockedExchange(&s.ctrl->hostReady, 1);
    Log("NODIX_Host64 ready (%ux%u, tearing=%d)", s.ctrl->width, s.ctrl->height, s.tearingSupported ? 1 : 0);

    LONGLONG lastSeq = s.ctrl->producedSeq;
    ULONGLONG lastFrameTick = 0;
    bool prevMenuOpen = false;
    bool menuTogglePending = false;
    bool wasShortcutDown = false;
    bool hasPresentedFrame = false;
    uint64_t presentedFrames = 0;
    uint32_t presentFailLogs = 0;
    WindowPlacementCache placementCache {};

    while (InterlockedCompareExchange(&s.ctrl->shutdownRequested, 0, 0) == 0 &&
           WaitForSingleObject(s.hGameProc, 0) == WAIT_TIMEOUT && IsWindow(s.gameHwnd))
    {
        MSG msg {};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        const bool menuOpen = (pIsMenuVisible != nullptr) ? (pIsMenuVisible() != FALSE) : false;
        if (menuOpen != prevMenuOpen)
        {
            g_menuOpen.store(menuOpen, std::memory_order_release);
            if (menuOpen)
                SyncWindowPlacement(s.gameHwnd, s.hostHwnd, gamePid, true, hasPresentedFrame, placementCache);
            ApplyMenuInputMode(s.hostHwnd, menuOpen);
            if (menuOpen)
                ForceForeground(s.hostHwnd);
            else
                ForceForeground(s.gameHwnd);
            prevMenuOpen = menuOpen;
            menuTogglePending = false;
        }

        // Toggle shortcut when game process holds foreground (when hostHwnd is foreground, OptiInput handles it)
        const int shortcutVk = (pGetShortcutKey != nullptr) ? pGetShortcutKey() : VK_INSERT;
        if (shortcutVk > 0 && shortcutVk < 256)
        {
            const HWND fg = GetForegroundWindow();
            DWORD fgPid = 0;
            if (fg != nullptr)
                GetWindowThreadProcessId(fg, &fgPid);
            if (fg != s.hostHwnd && (fg == s.gameHwnd || (gamePid != 0 && fgPid == gamePid)))
            {
                const bool downNow = (GetAsyncKeyState(shortcutVk) & 0x8000) != 0;
                if (wasShortcutDown && !downNow && pToggleMenu != nullptr)
                {
                    pToggleMenu();
                    menuTogglePending = true;
                }
                wasShortcutDown = downNow;
            }
            else
            {
                wasShortcutDown = false;
            }
        }

        SyncWindowPlacement(s.gameHwnd, s.hostHwnd, gamePid, menuOpen, hasPresentedFrame, placementCache);

        // the swapchain follows the window (the game goes borderless over the screen after its first frame)
        if (BlitReady(s) && s.swapChain != nullptr)
        {
            RECT crc {};
            if (GetClientRect(s.gameHwnd, &crc) && crc.right - crc.left >= 64 && crc.bottom - crc.top >= 64)
            {
                const UINT cw = static_cast<UINT>(crc.right - crc.left);
                const UINT ch = static_cast<UINT>(crc.bottom - crc.top);
                if (cw != s.scW || ch != s.scH)
                {
                    WaitForAllIdle(s);
                    DXGI_SWAP_CHAIN_DESC1 cur {};
                    UINT flags = s.tearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;
                    if (SUCCEEDED(s.swapChain->GetDesc1(&cur)))
                        flags = cur.Flags;
                    const HRESULT rhr = s.swapChain->ResizeBuffers(0, cw, ch, DXGI_FORMAT_B8G8R8A8_UNORM, flags);
                    Log("Swapchain to the window's size %ux%u -> %ux%u (hr=0x%08X)", s.scW, s.scH, cw, ch,
                        static_cast<unsigned>(rhr));
                    if (SUCCEEDED(rhr))
                    {
                        s.scW = cw;
                        s.scH = ch;
                    }
                }
            }
        }

        const uint32_t curW = s.ctrl->width;
        const uint32_t curH = s.ctrl->height;
        const uint32_t curGen = s.ctrl->shmGeneration;
        if (curGen != s.mappedGen || curW != s.width || curH != s.height)
            RebindTransfer(s);

        WaitForSingleObject(s.hEvt, (menuOpen || menuTogglePending) ? 16 : 33);

        if (InterlockedCompareExchange(&s.ctrl->shutdownRequested, 0, 0) != 0)
            break;

        const uint32_t postGen = s.ctrl->shmGeneration;
        if (postGen != s.mappedGen || s.ctrl->width != s.width || s.ctrl->height != s.height)
            RebindTransfer(s);

        const LONGLONG curSeq = s.ctrl->producedSeq;
        const UINT syncInterval =
            (s.ctrl->presentationInterval == 0 || s.ctrl->presentationInterval == 0x80000000u) ? 0u : 1u;

        if (curSeq > lastSeq)
        {
            if (CopyLatestFrameToSwapChain(s, curSeq))
            {
                lastSeq = curSeq;
                lastFrameTick = GetTickCount64();
                InterlockedExchange64(&s.ctrl->consumedSeq, curSeq);

                const HRESULT pHr = PresentHostSwapChain(s.swapChain, syncInterval, s.tearingSupported, 0u);
                if (SUCCEEDED(pHr))
                {
                    if (!hasPresentedFrame)
                        Log("First host swapchain Present succeeded (seq=%lld, hr=0x%08X)", curSeq,
                            static_cast<unsigned>(pHr));
                    hasPresentedFrame = true;
                    ++presentedFrames;
                    SyncWindowPlacement(s.gameHwnd, s.hostHwnd, gamePid, menuOpen, hasPresentedFrame, placementCache);
                }
                else if (presentFailLogs < 5)
                {
                    ++presentFailLogs;
                    Log("WARN: swapChain->Present failed (seq=%lld, hr=0x%08X)", curSeq, static_cast<unsigned>(pHr));
                }
                menuTogglePending = false;
            }
        }
        else if ((menuOpen || menuTogglePending) && s.swapChain != nullptr &&
                 (!hasPresentedFrame || GetTickCount64() - lastFrameTick > 100))
        {
            // Keep ImGui responsive when the 32-bit game is paused - only then: while the game sends frames, the menu
            // is drawn on them, and a Present in between them was a frame the generator took for a real one.
            RedrawLastFrame(s);
            const HRESULT pHr = PresentHostSwapChain(s.swapChain, 0u, s.tearingSupported, 0u);
            if (SUCCEEDED(pHr))
            {
                if (!hasPresentedFrame)
                    Log("First host menu Present succeeded (hr=0x%08X)", static_cast<unsigned>(pHr));
                hasPresentedFrame = true;
                ++presentedFrames;
                SyncWindowPlacement(s.gameHwnd, s.hostHwnd, gamePid, menuOpen, hasPresentedFrame, placementCache);
            }
            menuTogglePending = false;
        }
    }

    const LONG shutReq = InterlockedCompareExchange(&s.ctrl->shutdownRequested, 0, 0);
    const bool procExited = (WaitForSingleObject(s.hGameProc, 0) != WAIT_TIMEOUT);
    DWORD exitCode = 0;
    if (procExited)
        GetExitCodeProcess(s.hGameProc, &exitCode);
    const bool hwndValid = (IsWindow(s.gameHwnd) != FALSE);
    Log("Shutting down NODIX_Host64: shutdownRequested=%ld, gameProcExited=%d (exitCode=0x%08lX), gameHwndValid=%d, produced=%lld, consumed=%lld, presented=%llu",
        shutReq, procExited ? 1 : 0, static_cast<unsigned long>(exitCode), hwndValid ? 1 : 0,
        static_cast<long long>(s.ctrl->producedSeq), static_cast<long long>(s.ctrl->consumedSeq),
        static_cast<unsigned long long>(presentedFrames));
    InterlockedExchange(&s.ctrl->hostReady, 0);
    WaitForAllIdle(s);
    ReleaseUploadRing(s);
    ReleaseSharedGpuResources(s);
    ReleaseDepth(s); // NODIX r137
    ReleaseNative(s); // NODIX r138j

    SafeRelease(s.swapChain);
    SafeRelease(s.frameTex);
    SafeRelease(s.blitPso);
    SafeRelease(s.blitRoot);
    SafeRelease(s.rtvHeap);
    SafeRelease(s.srvHeap);
    for (UINT i = 0; i < kNodixDx9RingSlots; ++i)
    {
        SafeRelease(s.cmdLists[i]);
        SafeRelease(s.allocators[i]);
    }
    SafeRelease(s.copyFence);
    SafeCloseHandle(s.copyFenceEvent);

    SafeRelease(s.dx12SharedFence);
    SafeCloseHandle(s.sharedFenceHandle);
    SafeRelease(s.dx11Fence);
    SafeRelease(s.dx11Context4);
    SafeRelease(s.dx11Device5);
    SafeRelease(s.dx11Context);
    SafeRelease(s.dx11Device);

    SafeRelease(s.dx12Queue);
    SafeRelease(s.dx12Device);
    SafeRelease(s.factory2);

    if (s.hostHwnd != nullptr)
        DestroyWindow(s.hostHwnd);

    if (s.ctrl != nullptr)
        UnmapViewOfFile(s.ctrl);
    SafeCloseHandle(s.hEvt);
    SafeCloseHandle(s.hCtrlMap);
    SafeCloseHandle(s.hGameProc);

    if (g_logFile != nullptr)
    {
        fclose(g_logFile);
        g_logFile = nullptr;
    }
    // NODIX r138j: ended here, without the DLLs' own ends. The game is gone and everything of ours is released and
    // written; a normal exit made NVIDIA's RTX 20/30 frame generation package (nvngx_dlssg.dll -> sm86_backend.dll) and
    // DLSS 5 (nvngx_dlssnr.dll) run their unload code after Windows had already stopped their threads - 0xC0000005 in
    // sm86_backend.dll in 1 of 3 exits of tools\dx_test\game32 (r138i and r139 alike), a crash report every time.
    TerminateProcess(GetCurrentProcess(), 0);
    return 0;
}
