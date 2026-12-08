#include <pch.h>
#include "SuperMotionSwapChain.h"
#include "SuperMotionFG_Dx12.h"
#include "SuperMotionGameSR.h" // NODIX r138k
#include <Config.h>
#include <State.h>

#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "hid.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "windowsapp.lib")
#pragma comment(lib, "nvsdk_ngx_d.lib")

#include <d3d11.h>
#include <d3d11_4.h>
#include <dwmapi.h>
#include <setupapi.h>
#include <bcrypt.h>
#include <hidusage.h>
#include <hidpi.h>
#include <tlhelp32.h>
#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <DirectXMath.h>
#include <cstdio>
#include <cstdarg>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <algorithm>
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <string>
#include <vector>
#include <deque>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <chrono>
#include <memory>
#include <map>
#include <set>

#include "sm_options.h"
#include "sm_input_tap.h"
#include "dlss5_link.h"
#include "lf_hdr_display.h"
#include "lf_hdr_shaders.h"
#include "lf_signature.h"
#include <nvsdk_ngx.h>
typedef NVSDK_NGX_Result(NVSDK_CONV* PFN_NVSDK_NGX_DLSS_GetStatsCallback)(NVSDK_NGX_Parameter* InParams);
typedef NVSDK_NGX_Result(NVSDK_CONV* PFN_NVSDK_NGX_DLSS_GetOptimalSettingsCallback)(NVSDK_NGX_Parameter* InParams);
#include "include/nvsdk_ngx_helpers.h"

// ---- The REAL NGX core for the engine -------------------------------------------------------------------------
// OptiScaler is itself an NGX: it defines NVSDK_NGX_D3D12_Init, AllocateParameters, CreateFeature ... for the
// games it upscales. Linked into the same DLL, the engine's calls to those names bound to OptiScaler's own, not
// to NVIDIA's (nvsdk_ngx_d.lib loses to the object files): DLSS MFG was asked of OptiScaler's emulation, which
// has no frame generation - "NGX is not initialized on this adapter". The engine goes to the driver's NGX core
// (_nvngx.dll, found the way OptiScaler finds it for real DLSS: NVNGXProxy::InitNVNGX) through these instead.
#include <proxies/Nvngx_Proxy.h>
#include <proxies/Dxgi_Proxy.h>
#include <proxies/KernelBase_Proxy.h>
#include <misc/IdentifyGpu.h>

namespace sm_real_ngx
{
template <typename Fn> static Fn Export(const char* name)
{
    NVNGXProxy::InitNVNGX();
    const HMODULE core = NVNGXProxy::NVNGXModule();
    return core != nullptr ? reinterpret_cast<Fn>(KernelBaseProxy::GetProcAddress_()(core, name)) : nullptr;
}

static NVSDK_NGX_Result NVSDK_CONV Init(unsigned long long id, const wchar_t* path, ID3D12Device* device,
                                       const NVSDK_NGX_FeatureCommonInfo* info, NVSDK_NGX_Version version)
{
    static const auto fn = Export<PFN_D3D12_Init>("NVSDK_NGX_D3D12_Init");
    return fn ? fn(id, path, device, info, version) : NVSDK_NGX_Result_FAIL_FeatureNotSupported;
}

static NVSDK_NGX_Result NVSDK_CONV InitProject(const char* project, NVSDK_NGX_EngineType type, const char* engineVersion,
                                              const wchar_t* path, ID3D12Device* device,
                                              const NVSDK_NGX_FeatureCommonInfo* info, NVSDK_NGX_Version version)
{
    static const auto fn = Export<PFN_D3D12_Init_ProjectID>("NVSDK_NGX_D3D12_Init_ProjectID");
    return fn ? fn(project, type, engineVersion, path, device, version, info) : NVSDK_NGX_Result_FAIL_FeatureNotSupported;
}

static NVSDK_NGX_Result NVSDK_CONV Allocate(NVSDK_NGX_Parameter** out)
{
    static const auto fn = Export<PFN_D3D12_AllocateParameters>("NVSDK_NGX_D3D12_AllocateParameters");
    return fn ? fn(out) : NVSDK_NGX_Result_FAIL_FeatureNotSupported;
}

static NVSDK_NGX_Result NVSDK_CONV Destroy(NVSDK_NGX_Parameter* parameters)
{
    static const auto fn = Export<PFN_D3D12_DestroyParameters>("NVSDK_NGX_D3D12_DestroyParameters");
    return fn ? fn(parameters) : NVSDK_NGX_Result_FAIL_FeatureNotSupported;
}

// Never shut NGX down on the game's device: the game's own DLSS / Streamline DLSS-G live on the same core.
static NVSDK_NGX_Result NVSDK_CONV Shutdown1(ID3D12Device*) { return NVSDK_NGX_Result_Success; }

static NVSDK_NGX_Result NVSDK_CONV Create(ID3D12GraphicsCommandList* list, NVSDK_NGX_Feature feature,
                                         NVSDK_NGX_Parameter* parameters, NVSDK_NGX_Handle** handle)
{
    static const auto fn = Export<PFN_D3D12_CreateFeature>("NVSDK_NGX_D3D12_CreateFeature");
    return fn ? fn(list, feature, parameters, handle) : NVSDK_NGX_Result_FAIL_FeatureNotSupported;
}

static NVSDK_NGX_Result NVSDK_CONV Release(NVSDK_NGX_Handle* handle)
{
    static const auto fn = Export<PFN_D3D12_ReleaseFeature>("NVSDK_NGX_D3D12_ReleaseFeature");
    return fn ? fn(handle) : NVSDK_NGX_Result_FAIL_FeatureNotSupported;
}

static NVSDK_NGX_Result NVSDK_CONV Evaluate(ID3D12GraphicsCommandList* list, const NVSDK_NGX_Handle* handle,
                                           NVSDK_NGX_Parameter* parameters, PFN_NVSDK_NGX_ProgressCallback callback)
{
    static const auto fn = Export<PFN_D3D12_EvaluateFeature>("NVSDK_NGX_D3D12_EvaluateFeature");
    return fn ? fn(list, handle, parameters, callback) : NVSDK_NGX_Result_FAIL_FeatureNotSupported;
}
} // namespace sm_real_ngx

#define NVSDK_NGX_D3D12_Init sm_real_ngx::Init
#define NVSDK_NGX_D3D12_Init_with_ProjectID sm_real_ngx::InitProject
#define NVSDK_NGX_D3D12_AllocateParameters sm_real_ngx::Allocate
#define NVSDK_NGX_D3D12_DestroyParameters sm_real_ngx::Destroy
#define NVSDK_NGX_D3D12_Shutdown1 sm_real_ngx::Shutdown1
#define NVSDK_NGX_D3D12_CreateFeature sm_real_ngx::Create
#define NVSDK_NGX_D3D12_ReleaseFeature sm_real_ngx::Release
#define NVSDK_NGX_D3D12_EvaluateFeature sm_real_ngx::Evaluate
// -----------------------------------------------------------------------------------------------------------------

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

#include "lf_types.h"
#include "lf_declare.h"
#include "lf_state.h"
#include "lf_shader_cache.inl"

#include "capture_shortcuts.inl"
#include "lf_show_relay.inl"
#include "lf_smsr.inl"
#include "lf_window_fill.inl"
#include "sm_front.inl"
#include "sm_nooverlay.inl"
#include "lf_vrr.inl"
#include "lf_latency.inl"
#include "lf_counter.inl"
#include "sm_banner.inl"
#include "sm_learn.inl"
#include "sm_rtss.inl"
#include "sm_dlssg_preset.inl"
#include "lf_hdr_show.inl"
#include "lf_ofa.inl"
#include "lf_dlssg.inl"
#include "lf_estimate.inl"
#include "lf_own_motion.inl"
#include "sm_guard.inl"

#include "lf_trace.inl"
#include "lf_gpu_core.inl"
#include "sm_spout.inl"
#include "lf_settings.inl"
#include "sm_control.inl"
#include "lf_desktop.inl"
#include "sm_dlss5_link.inl"
#include "lf_luma.inl"
#include "lf_pipeline.inl"
#include "lf_ngx.inl"
#include "lf_bloom.inl"
#include <dlssnr/DlssNr_CompatibilityRuntime.h>
static void LoopBeat(); // (sm_loop.inl)
#include "lf_dlss5.inl"   // NODIX: the engine's DLSS 5 on the picture (DX9 bridge, no upscaler call there)
#include "lf_show.inl"
#include "xe_mfg.inl"
#include "lf_timing.inl"
#include "lf_shader_warm.inl"
#include "sm_source.inl"
#include "sm_cursor.inl"
#include "sm_video.inl"
#include "sm_loop.inl"

static Pipeline g_inproc_pipe = {};
static UINT g_inproc_w = 0;
static UINT g_inproc_h = 0;
static DXGI_FORMAT g_inproc_format = DXGI_FORMAT_UNKNOWN;
static int g_inproc_flow_share = 0;
static UINT g_inproc_pic_scale = 1;
static unsigned g_inproc_real_count = 0;
static ULONGLONG g_inproc_fps_tick = 0;
static std::mutex g_inproc_mutex;

static SuperMotionNativeFrameData g_opti_frame {};
// NODIX r136: the DX9 bridge's depth, waiting for the next Present (SuperMotionSetBridgeDepth).
static std::mutex g_bridge_depth_mutex;
static SuperMotionNativeFrameData g_bridge_depth {};
// NODIX r138j: the DX9 bridge's frame at the game's own size (SuperMotionSetBridgeColor), waiting for the next Present,
// and the engine's own copy of it (made at that Present, behind the wait for the game's queue).
static ID3D12Resource *g_bridge_color = nullptr;   // (guarded by g_bridge_depth_mutex; the host's, not held)
static UINT g_bridge_color_w = 0, g_bridge_color_h = 0;
static ID3D12Resource *g_native_copy = nullptr;
static UINT g_native_copy_w = 0, g_native_copy_h = 0;
static DXGI_FORMAT g_native_copy_format = DXGI_FORMAT_UNKNOWN;
// The game's own vectors, kept beside the verified ones that took their place this frame (OptiGameVerify).
static ID3D12Resource *g_opti_raw_velocity = nullptr;
static D3D12_RESOURCE_STATES g_opti_raw_velocity_state = D3D12_RESOURCE_STATE_COMMON;
static std::mutex g_opti_status_mutex;
static std::string g_opti_native_status = "Standalone SwapChain";

static DXGI_FORMAT OptiResolveSrvFormat(DXGI_FORMAT fmt, bool isDepth = false)
{
    switch (fmt)
    {
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
        return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM:
        return isDepth ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R16_FLOAT;
    case DXGI_FORMAT_R16G16_TYPELESS:
        return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS:
        return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    default:
        return fmt;
    }
}

static const char kOptiNativeHlsl[] = R"hlsl(
cbuffer Params : register(b0)
{
    float outW;
    float outH;
    float srcW;
    float srcH;
    float scaleX;
    float scaleY;
    float searchW;
    float searchH;
    float mode;
    float invertedDepth;
    float pad0;
    float pad1;
};

Texture2D<float4> Src0 : register(t0);
Texture2D<float4> Src1 : register(t1);
RWTexture2D<float2> OutMV2 : register(u0);
RWTexture2D<float4> OutMV4 : register(u1);
RWTexture2D<uint> OutMarks : register(u0);
RWTexture2D<float> OutDepth : register(u0);
SamplerState Lin : register(s0);

// srcW x srcH is the part of Src0 the game filled (OptiScaler's render size), which can be smaller than the
// texture under dynamic resolution: read by pixel inside it, never by UV over the whole texture.
int3 SrcTexel(float2 uv)
{
    return int3(min(uv * float2(srcW, srcH), float2(srcW, srcH) - 1.0f), 0);
}

// Game motion vectors (FSR / DLSS convention): current pixel -> where it was in the previous frame; times
// scale = pixels of the motion vector's own size. Read by point: a linear read mixes an object's vector with
// the background's at its edges.
[numthreads(8, 8, 1)]
void CSVelocityToWork(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)outW || id.y >= (uint)outH) return;
    const float2 uv = (float2(id.xy) + 0.5f) / float2(outW, outH);
    const float2 rawMV = Src0.Load(SrcTexel(uv)).xy;
    const float2 mvWork = rawMV * float2(scaleX, scaleY) * (float2(outW, outH) / max(float2(srcW, srcH), 1.0f));
    OutMV2[id.xy] = mvWork;
}

// The game's vector at a place of the search (its texels), in the search's texels: where that pixel of the frame
// after was in the frame before.
float2 BackAt(float2 at)
{
    const float2 search = max(float2(searchW, searchH), 1.0f);
    const float2 rawMV = Src0.Load(SrcTexel(saturate(at / search))).xy;
    return rawMV * float2(scaleX, scaleY) * (search / max(float2(srcW, srcH), 1.0f));
}

// SMFG's words for its blocks from the game's motion vectors: zw the way back (frame after -> before, from the block
// in the frame after: the game's own vector), xy the way forward (frame before -> after, from the block in the frame
// before). The game gives only the way back, at the frame after's pixels; the way forward of what is at a place in
// the frame before is the way back of where it went - found by following it (a fixed point, four steps). Taken as
// the way back of the same place instead, a moving body's edge read the world's vector behind it.
[numthreads(8, 8, 1)]
void CSVelocityToMsmNet(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)outW || id.y >= (uint)outH) return;
    const float2 at = float2(id.xy) * 2.0f + 1.0f;      // the block's middle, in the search's texels
    const float2 back = BackAt(at);
    float2 forth = -back;
    [unroll] for (int i = 0; i < 4; ++i) forth = -BackAt(at + forth);
    OutMV4[id.xy] = float4(forth, back);
}

[numthreads(8, 8, 1)]
void CSDepthToWork(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)outW || id.y >= (uint)outH) return;
    const float2 uv = (float2(id.xy) + 0.5f) / float2(outW, outH);
    float d = Src0.Load(SrcTexel(uv)).x;
    if (invertedDepth > 0.5f) d = 1.0f - saturate(d);
    OutDepth[id.xy] = d;
}

// The HUD map the presenter reads (sm_hud.h, Show): 1 where the game draws its HUD, from the game's own HUDless
// picture (mode 0: the real frame differs from it there) or its UI picture (mode 1: drawn there). outW x outH: the
// map; srcW x srcH: the real frame; scaleX/Y: the frame's pixels a map pixel (1 for the game's own maps);
// searchW/H: the HUDless / UI picture's filled part. The map is a buffer of half floats, a row of outW after another.
RWBuffer<float> OutMap : register(u0);

bool HudAt(float2 p)
{
    if (p.x < 0.0f || p.y < 0.0f || p.x >= srcW || p.y >= srcH) return false;
    const int2 other = int2(min(p / float2(srcW, srcH) * float2(searchW, searchH), float2(searchW, searchH) - 1.0f));
    if (mode < 0.5f)
    {
        const float3 d = abs(Src0.Load(int3(p, 0)).rgb - Src1.Load(int3(other, 0)).rgb);
        return max(d.r, max(d.g, d.b)) > 0.06f;
    }
    const float4 ui = Src1.Load(int3(other, 0));
    return max(ui.a, max(ui.r, max(ui.g, ui.b))) > 0.03f;
}

// How much of the HUD is at a place: 0 the world, 1 the HUD alone - from how far the real frame is from the game's
// HUDless picture there (or the UI picture's own cover). Soft: the presenter blends by it (sm_hud.h, smoothstep 0.3 ..
// 0.7), so a glyph's faint glow is taken in part and its edge does not cut a hard ring into the world around it.
float HudAmount(float2 p)
{
    if (p.x < 0.0f || p.y < 0.0f || p.x >= srcW || p.y >= srcH) return 0.0f;
    const int2 other = int2(min(p / float2(srcW, srcH) * float2(searchW, searchH), float2(searchW, searchH) - 1.0f));
    if (mode < 0.5f)
    {
        const float3 d = abs(Src0.Load(int3(p, 0)).rgb - Src1.Load(int3(other, 0)).rgb);
        return saturate((max(d.r, max(d.g, d.b)) - 0.02f) / 0.10f);
    }
    const float4 ui = Src1.Load(int3(other, 0));
    return saturate((max(ui.a, max(ui.r, max(ui.g, ui.b))) - 0.01f) / 0.10f);
}

// The place's own amount - where at least two of its eight neighbours differ too. A glyph's stroke has neighbours
// that do; the game's grain, dither and sharpening after its HUDless picture is a pixel here and there - that is the
// world, and it is generated.
[numthreads(8, 8, 1)]
void CSHudMap(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)outW || id.y >= (uint)outH) return;
    const float2 c = (float2(id.xy) + 0.5f) * float2(scaleX, scaleY);
    const float2 reach = max(float2(scaleX, scaleY) * 0.34f, float2(1.0f, 1.0f));
    const float own = HudAmount(c);
    uint around = 0;
    for (int j = -1; j <= 1; ++j)
        for (int i = -1; i <= 1; ++i)
            if (i != 0 || j != 0) around += HudAmount(c + float2(i, j) * reach) > 0.3f ? 1u : 0u;
    OutMap[id.y * (uint)outW + id.x] = around >= 2 ? own : 0.0f;
}

// The real frame without its HUD, for the generator (OptiNativeClean): the game's HUDless picture at the picture's
// size. Src1: the HUDless picture (its filled part searchW x searchH); OutClean: outW x outH.
RWTexture2D<float4> OutClean : register(u0);

[numthreads(8, 8, 1)]
void CSHudlessToClean(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)outW || id.y >= (uint)outH) return;
    const float2 uv = (float2(id.xy) + 0.5f) / float2(outW, outH);
    const int2 at = int2(min(uv * float2(searchW, searchH), float2(searchW, searchH) - 1.0f));
    OutClean[id.xy] = float4(Src1.Load(int3(at, 0)).rgb, 1.0f);
}

[numthreads(8, 8, 1)]
void CSHudMarks(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)outW || id.y >= (uint)outH) return;
    const float2 uv = (float2(id.xy) + 0.5f) / float2(outW, outH);
    if (mode < 0.5f)
    {
        const float3 bb = Src0.Load(int3(id.xy, 0)).rgb;
        const float3 hl = Src1.SampleLevel(Lin, uv, 0).rgb;
        const float3 diff = abs(bb - hl);
        const float m = max(diff.r, max(diff.g, diff.b));
        if (m > 0.035f)
            OutMarks[id.xy] = 128u | 64u | 24u;
    }
    else
    {
        const float4 ui = Src1.SampleLevel(Lin, uv, 0);
        const float m = max(ui.a, max(ui.r, max(ui.g, ui.b)));
        if (m > 0.025f)
            OutMarks[id.xy] = 128u | 64u | 24u;
    }
}
)hlsl";

// ---- NODIX game-motion generator --------------------------------------------------------------------------------
// SMFG's frames in between when the game hands over its own motion vectors and depth (Streamline / the upscaler):
// made pixel by pixel from what the game says, not from a motion looked for in 4x4 blocks. Each pixel of the frame
// after is carried to where it is at the moment asked (the nearest to the camera wins where two land on one place);
// a place none reached (what a moving thing uncovers) takes the movement of the world behind it around it, and its
// colour from the frame that shows it. No block is ever drawn whole: no squares behind a car.
// NODIX r105: how many tables of views each of the native pipes keeps in turn. Each draw writes its own table and the
// card reads it when it runs - pairs later, with frames drawn ahead and the presenter's delay. 64 were a few pairs at
// 6X - 12X (a frame in between, its HUD, the check and the verification each take one): a table written again while
// the card still read the old one bound another picture, and squares of it (black, as often as not) came up in
// random places, most in fast motion, when the card is busiest. 1024: seconds of them.
static constexpr UINT kOptiTables = 1024;

static const char kGameWarpHlsl[] = R"hlsl(
cbuffer K : register(b0)
{
    float outW; float outH; float mvW; float mvH;
    float scaleX; float scaleY; float moment; float inverted;
    float depW; float depH; float hasDepth; float hasDepthBefore;
    float hasShown; float hasVelBefore; float debugView; float hasFlow;
};
Texture2D<float4> Before : register(t0);
Texture2D<float4> After : register(t1);
Texture2D<float4> Vel : register(t2);
Texture2D<float4> Dep : register(t3);
Texture2D<float4> DepBefore : register(t4);   // the frame before's depth (taken at its Present), same size as Dep
// CSGameDraw with the game's HUDless pictures (hasShown): Before / After are those, these the real frames as shown.
Texture2D<float4> ShownBefore : register(t5);
Texture2D<float4> ShownAfter : register(t6);
// r107: where the HUD is, 0 .. 1 - made once a pair by CSHudMask from the four pictures above.
Texture2D<float> HudMask : register(t7);
// r109: the frame before's own motion vectors (as Vel, of the pair before) - hasVelBefore.
Texture2D<float4> VelBefore : register(t8);
// r111: the picture's own motion of the pair (CSFlow), a vector each 4 x 4 pixels - hasFlow.
Texture2D<float2> Flow : register(t9);
// r117: the pair's cut count (CSCutScore), [0].
Buffer<uint> Cut : register(t10);
RWTexture2D<uint> Near : register(u0);
RWTexture2D<float2> Move : register(u1);
RWTexture2D<float4> Out : register(u2);
SamplerState Lin : register(s0);

static const float kKey = 16777000.0f;

// How near the camera a place of the frame after is, 0 far .. 1 near (0.5 everywhere without depth).
float Closeness(float2 uv)
{
    if (hasDepth < 0.5f) return 0.5f;
    const int2 at = int2(min(saturate(uv) * float2(depW, depH), float2(depW, depH) - 1.0f));
    const float d = saturate(Dep.Load(int3(at, 0)).x);
    return inverted > 0.5f ? d : 1.0f - d;
}

// The same of the frame before (hasDepthBefore 0: not known - -1).
float ClosenessBefore(float2 uv)
{
    if (hasDepthBefore < 0.5f) return -1.0f;
    const int2 at = int2(min(saturate(uv) * float2(depW, depH), float2(depW, depH) - 1.0f));
    const float d = saturate(DepBefore.Load(int3(at, 0)).x);
    return inverted > 0.5f ? d : 1.0f - d;
}

// Whether `other` is clearly nearer the camera than `mine` (closeness, 0 far .. 1 near). Relative: depth that goes
// as 1 / distance has a car at 10 m and the road at 12 m 0.002 apart - an absolute tolerance (0.02) took them for one
// surface, and the road was drawn over the car, the car over the road.
bool Nearer(float other, float mine)
{
    return other > mine * 1.04f + 0.00002f;
}

// Where the frame after's pixel at this motion texel came from, as the way it went: frame before -> after, in
// pixels of the output. (The game's vectors point back, after -> before, in texels of their own picture times scale.)
float2 Went(int2 texel)
{
    const float2 back = Vel.Load(int3(texel, 0)).xy * float2(scaleX, scaleY) * float2(outW / mvW, outH / mvH);
    return -back;
}

// How the frame before's pixel at `px` (output pixels) goes on to the frame after: the way it came, by the frame
// before's own vectors (a steady motion over three frames) - for what the frame after no longer shows.
float2 WentBefore(float2 px)
{
    const int2 t = int2(min(max(px, 0.0f) / float2(outW, outH) * float2(mvW, mvH), float2(mvW, mvH) - 1.0f));
    return -VelBefore.Load(int3(t, 0)).xy * float2(scaleX, scaleY) * float2(outW / mvW, outH / mvH);
}

// r112: whether a vector is the covering thing's way rather than the world behind's - told by motion, not by depth.
// A car far down a road is as far from the camera as the road it stands on, and a road seen in perspective is nearer
// below than above: told by depth, the road beside the car was "the car" (capture 09:10:43).
bool LikeOccluder(float2 v, float2 occ, float2 bg)
{
    return length(v - occ) < 0.5f * length(v - bg);
}

// ... or clearly nearer than the world behind: by a seventh and more (a car near the camera, its turning parts each
// their own way), never by the few hundredths a road seen in perspective changes over a car's width.
bool ClearlyNearer(float other, float mine)
{
    return other > mine * 1.15f + 0.00002f;
}

// r115: the world behind's way rather than the covering thing's - then depth says nothing more (a road seen from
// above is as far as a car's floor). Hidden: going as the covering thing goes, or clearly nearer and NOT going as the
// world behind goes (a turning car's window near the camera: its way is neither, its depth says it).
bool LikeBackground(float2 v, float2 occ, float2 bg)
{
    return length(v - bg) < 0.5f * length(v - occ);
}

bool HiddenBy(float2 v, float sampleNear, float bgNear, float2 occ, float2 bg)
{
    // (Nothing uncovers anything where the covering thing and the world behind go alike - and there depth alone took
    // the shadowed road beside a car for the car.)
    if (length(occ - bg) < 2.0f) return false;
    // (Depth is not used where the ways are known: tried as "clearly nearer and not going as the world", it still took
    // the shadowed road beside a car seen from above for the car - the band came back.)
    return LikeOccluder(v, occ, bg);
}

float2 WentAt(float2 px)
{
    return Went(int2(min(max(px, 0.0f) / float2(outW, outH) * float2(mvW, mvH), float2(mvW, mvH) - 1.0f)));
}

// r119: the world's colour close by at this moment - sixteen ways round at 2, 4, 8 and 16 px, the nearer weighed more,
// of what landed no nearer than `bgKey`: smooth from one place to the next (see CSGameDraw).
float3 RingFill(int2 p, float bgKey, float moment, out float hits)
{
    float3 sum = float3(0.0f, 0.0f, 0.0f);
    hits = 0.0f;
    [loop] for (int r = 2; r <= 16; r *= 2)
    {
        [loop] for (int k = 0; k < 16; ++k)
        {
            float sn, cs;
            sincos(float(k) * 0.39269908f + float(r) * 0.2f, sn, cs);
            const int2 q = clamp(p + int2(round(float2(cs, sn) * float(r))), int2(0, 0), int2(outW, outH) - 1);
            const uint n = Near[q];
            if (n == 0u || float(n) > bgKey) continue;
            const float w = 1.0f / float(r);
            sum += After.SampleLevel(Lin, saturate((float2(q) + 0.5f + (1.0f - moment) * Move[q]) / float2(outW, outH)), 0).rgb * w;
            hits += w;
        }
    }
    return hits > 0.0f ? sum / hits : sum;
}

[numthreads(8, 8, 1)]
void CSGameClear(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)outW || id.y >= (uint)outH) return;
    Near[id.xy] = 0u;
    Move[id.xy] = float2(0.0f, 0.0f);
}

// The frame after's pixels carried back to the moment: each lands on the places it covers there.
void Landing(uint2 id, out float2 went, out uint key, out int2 first, out int span)
{
    went = Went(int2(id));
    const float2 per = float2(outW / mvW, outH / mvH);
    const float2 at = (float2(id) + 0.5f) * per - (1.0f - moment) * went;
    key = uint(Closeness((float2(id) + 0.5f) / float2(mvW, mvH)) * kKey) + 1u;
    span = int(ceil(max(per.x, per.y))) + 1;
    first = int2(floor(at - 0.5f * span + 0.5f));
}

[numthreads(8, 8, 1)]
void CSGameScatterNear(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)mvW || id.y >= (uint)mvH) return;
    float2 went; uint key; int2 first; int span;
    Landing(id.xy, went, key, first, span);
    for (int y = 0; y < span; ++y)
        for (int x = 0; x < span; ++x)
        {
            const int2 to = first + int2(x, y);
            if (to.x < 0 || to.y < 0 || to.x >= (int)outW || to.y >= (int)outH) continue;
            InterlockedMax(Near[to], key);
        }
}

[numthreads(8, 8, 1)]
void CSGameScatterMove(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)mvW || id.y >= (uint)mvH) return;
    float2 went; uint key; int2 first; int span;
    Landing(id.xy, went, key, first, span);
    for (int y = 0; y < span; ++y)
        for (int x = 0; x < span; ++x)
        {
            const int2 to = first + int2(x, y);
            if (to.x < 0 || to.y < 0 || to.x >= (int)outW || to.y >= (int)outH) continue;
            if (Near[to] == key) Move[to] = went;
        }
}

)hlsl" R"hlsl(
[numthreads(8, 8, 1)]
void CSGameDraw(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)outW || id.y >= (uint)outH) return;
    const int2 p = int2(id.xy);
    // (r117: a cut - see CSCutScore: the nearer real frame, as shown where the shown frames are here.)
    // (r118: the frame before's own vectors only if the pair before was no cut - across a camera's jump they are another
    // view's, and the first pair after one drew the car's bumper twice; capture 10:29:26, its last pair.)
    const bool velBeforeOk = hasVelBefore > 0.5f && Cut[1] <= 4608u;
    if (Cut[0] > 4608u)
    {
        const int3 at = int3(p, 0);
        const float3 nearer = hasShown > 0.5f ? (moment < 0.5f ? ShownBefore.Load(at).rgb : ShownAfter.Load(at).rgb)
                                              : (moment < 0.5f ? Before.Load(at).rgb : After.Load(at).rgb);
        Out[p] = float4(nearer, 1.0f);
        return;
    }
    uint mine = Near[p];
    float2 went = Move[p];
    bool hole = mine == 0u;
    // r119: a crack, not an uncovered place - landed on all round (two rings, 12 of 16 places): a surface turning to the
    // camera spreads, and its own pixels carried from the frame after leave thin gaps between them. Taken for
    // uncovered places, they were read from the frame before - a door's white paint dotted all over (capture 08:59:20).
    // The nearest thing landed around, its way.
    if (hole)
    {
        uint nearest = 0u, landed = 0u;
        [unroll] for (int r = 1; r <= 2; ++r)
            [unroll] for (int k = 0; k < 8; ++k)
            {
                const int2 dir = int2(k == 0 || k == 3 || k == 5 ? -1 : (k == 1 || k == 6 ? 0 : 1), k < 3 ? -1 : (k < 5 ? 0 : 1));
                const uint n = Near[clamp(p + dir * r, int2(0, 0), int2(outW, outH) - 1)];
                if (n != 0u) { ++landed; nearest = max(nearest, n); }
            }
        if (landed >= 12u)
        {
            float2 sum = float2(0.0f, 0.0f);
            float count = 0.0f;
            [unroll] for (int r = 1; r <= 2; ++r)
                [unroll] for (int k = 0; k < 8; ++k)
                {
                    const int2 dir = int2(k == 0 || k == 3 || k == 5 ? -1 : (k == 1 || k == 6 ? 0 : 1), k < 3 ? -1 : (k < 5 ? 0 : 1));
                    const int2 q = clamp(p + dir * r, int2(0, 0), int2(outW, outH) - 1);
                    const uint n = Near[q];
                    if (n != 0u && float(n) >= float(nearest) * 0.98f) { sum += Move[q]; count += 1.0f; }
                }
            went = sum / max(count, 1.0f);
            mine = nearest;
            hole = false;
        }
    }
    // r110: uncovered behind something nearer, and the world around it there - its colour at this moment, as the
    // pixels of the frame after that landed on the grid's points show it (for a place neither frame shows, below).
    bool behind = false;
    // r112: the world behind's NEAREST key around (the road right beside the car) - what "nearer than the world behind"
    // is judged by. By the farthest (the road 60 px further up, far off in perspective) the road beside the car was
    // "nearer than the world" itself: taken for the car, a crescent of fill along its front (capture 09:10:43).
    uint bgNear = 0u;
    float2 occWent = float2(0.0f, 0.0f), bgWent = float2(0.0f, 0.0f);   // r112: the covering thing's way, the world's
    float3 fill = float3(0.0f, 0.0f, 0.0f);
    float fillW = 0.0f;
    if (hole)
    {
        // Uncovered: no pixel of the frame after landed here. r109, three cases, told by what the frame after shows
        // at this very place (its vector and depth) - all three found with tools\capture\smfg_offline on a capture
        // of a camera turning round a car (08:37:21, 650 px a pair):
        //  1. Nothing nearer than the world around: a strip at the screen's edge, a crack where the picture spreads.
        //     The game's vector here, as it is - one smooth field.
        //  2. Something nearer (the car, the weapon) that hides what is here: the road behind it, moving as the
        //     things FARTHER than that car move, on a grid of the picture's own (32 px, four by four cells around),
        //     tent-weighted - the same points for a whole cell, their weights changing smoothly, and which of them
        //     count is told by the car's depth, the same in every cell: the road comes out as one piece. (Rays from
        //     each place found other points each - stair steps; the grid with "the farthest of its points" decided
        //     cell by cell - 32 px columns.)
        //  3. Neither found (an uncovered place far wider than the grid): along rays, the farthest found.
        const int2 texel = int2(min((float2(p) + 0.5f) / float2(outW, outH) * float2(mvW, mvH), float2(mvW, mvH) - 1.0f));
        const float2 here = Went(texel);
        occWent = here;
        const float hereNear = Closeness((float2(p) + 0.5f) / float2(outW, outH));
        const uint hereKey = uint(hereNear * kKey) + 1u;
        const float cellSize = 32.0f;
        const int2 cell = int2(floor(float2(p) / cellSize));
        // Is anything around clearly farther than what the frame after shows here?
        float2 gsum = float2(0.0f, 0.0f);
        float gw = 0.0f;
        uint gfar = 0xFFFFFFFFu;
        [unroll] for (int gj = -1; gj <= 2; ++gj)
            [unroll] for (int gi = -1; gi <= 2; ++gi)
            {
                const int2 q = clamp((cell + int2(gi, gj)) * 32, int2(0, 0), int2(outW, outH) - 1);
                const uint n = Near[q];
                if (n == 0u || !Nearer(hereNear, float(n - 1u) / kKey)) continue;
                const float2 d = abs(float2(q) - (float2(p) + 0.5f)) / (2.0f * cellSize);
                const float w = saturate(1.0f - d.x) * saturate(1.0f - d.y);
                gsum += Move[q] * w;
                gw += w;
                gfar = min(gfar, n);
                bgNear = max(bgNear, n);
                fill += After.SampleLevel(Lin, saturate((float2(q) + 0.5f + (1.0f - moment) * Move[q]) / float2(outW, outH)), 0).rgb * w;
                fillW += w;
            }
        uint farthest = hereKey;                      // (behind: r110, uncovered behind something nearer - 2, 3)
        if (gw > 1e-3f)
        {
            went = gsum / gw;                         // 2
            farthest = gfar;
            behind = true;
        }
        else
        {
            // 3 - or 1, where nothing farther is found anywhere around.
            uint rayFar = 0xFFFFFFFFu;
            float2 rayWent = here;
            bool found = false;
            int more = 1;
            [loop] for (int r = 2; r <= 256 && more >= 0; r *= 2)
            {
                if (found) --more;
                [unroll] for (int k = 0; k < 8; ++k)
                {
                    const int2 dir = int2(k == 0 || k == 3 || k == 5 ? -1 : (k == 1 || k == 6 ? 0 : 1), k < 3 ? -1 : (k < 5 ? 0 : 1));
                    const int2 q = clamp(p + dir * r, int2(0, 0), int2(outW, outH) - 1);
                    const uint n = Near[q];
                    if (n != 0u && n < rayFar) { rayFar = n; rayWent = Move[q]; found = true; }
                }
            }
            if (found && Nearer(hereNear, float(rayFar - 1u) / kKey)) { went = rayWent; farthest = rayFar; behind = true; bgNear = rayFar; }   // 3
            else { went = here; farthest = found ? min(rayFar, hereKey) : hereKey; }                         // 1
        }
        // r109: and where the frame before's own vectors are known - what is here is seen in the frame before only, and
        // it moves as it moved there: the place of the frame before that comes here at this moment, found by its own
        // vectors (a fixed point, four steps from the guess above). The guesses above are the world AROUND it, and
        // in a turn round a car the road at the screen's edge moves otherwise than the buildings beside it (parallax):
        // a seam in the strip.
        // (Only where the place is in the frame before at all, by the guess and by the answer: a crack in the strip that
        // comes in at the other edge is seen in the frame after only - drawn by the frame before's vectors it was a
        // mesh of lines over the sky.)
        // (r110: "behind" only where the frame after really hides the world behind: where that world is in the frame
        // after, something nearer stands. A place merely farther than what the frame after shows here - the road at
        // the screen's edge beside far buildings - is no car's shadow: a grey band in the strip, read so.)
        {
            // (r115: what hides it is what the frame after shows WHERE the world behind would be there - not what it shows
            // at this very place: a car turning away leaves road at this place in the frame after, and the car itself
            // stands where the road behind it is; read here, nothing hid anything, and the car's window was drawn pale
            // over the road from the frame before (capture 08:49:18). Hidden there: going clearly otherwise than the
            // world. By motion, not depth - a camera looking down on a car has the road beside it as far as the car's
            // floor, and depth took the shadowed road for the car: a band in every frame in between (capture 09:39:24).)
            bgWent = went;
            const float2 bAt = float2(p) + 0.5f + (1.0f - moment) * went;
            const bool bOn = all(bAt >= 0.0f) && all(bAt < float2(outW, outH));
            occWent = bOn ? WentAt(bAt) : bgWent;
            behind = bOn && length(occWent - bgWent) > 2.0f;
            if (behind && bgNear == 0u) bgNear = farthest;
        }
        const float2 seenAt = float2(p) + 0.5f - moment * went;
        if (velBeforeOk && all(seenAt >= 0.0f) && all(seenAt < float2(outW, outH)))
        {
            float2 vb = went;
            [unroll] for (int i = 0; i < 4; ++i) vb = WentBefore(float2(p) + 0.5f - moment * vb);
            const float2 at = float2(p) + 0.5f - moment * vb;
            // (r110: behind something, only the world behind it - where the frame before's vectors lead onto that very
            // car (it stood there in the frame before, turning), they were its own way, and a pale second car's front
            // was drawn over the road beside it (capture 08:49:18). The world behind is as far as the farthest around.)
            const float there = ClosenessBefore(at / float2(outW, outH));
            const bool ontoNearer = behind && HiddenBy(WentBefore(at), there, float(bgNear - 1u) / kKey, occWent, bgWent);
            if (all(at >= 0.0f) && all(at < float2(outW, outH)) && !ontoNearer) went = vb;
        }
        mine = farthest;
    }
    const float2 size = float2(outW, outH);
    const float2 uvA = (float2(p) + 0.5f - moment * went) / size;
    const float2 uvB = (float2(p) + 0.5f + (1.0f - moment) * went) / size;
    float3 a = Before.SampleLevel(Lin, saturate(uvA), 0).rgb;
    float3 b = After.SampleLevel(Lin, saturate(uvB), 0).rgb;
    // Which of the two frames shows THIS surface where it is taken from - nothing nearer the camera in front of it
    // there: the frame after by its depth; the frame before by its own (taken at its Present), so that a weapon,
    // a car, a person standing on the screen before the world going by is not taken for the world behind it.
    const float own = float(mine - 1u) / kKey;
    const float inAfter = Closeness(uvB);
    const float inBefore = ClosenessBefore(uvA);
    bool seeB = hasDepth < 0.5f || !Nearer(inAfter, own);
    bool seeA = inBefore < 0.0f || !Nearer(inBefore, own);
    const bool onA = all(uvA >= 0.0f) && all(uvA <= 1.0f), onB = all(uvB >= 0.0f) && all(uvB <= 1.0f);
    if (!onA) seeA = false;
    if (!onB) seeB = false;
    // r109: an uncovered place IS seen in the frame before (no pixel of the frame after came here) - the depth test
    // against "own" (here only a stand-in: the world around, or what the frame after shows here) does not overrule
    // that. It took the frame after instead at the screen's edge in a turn, sampled off the picture: its last column
    // drawn out across the whole strip (capture 08:37:21).
    if (hole && onA) seeA = true;
    // r110: but behind something (2, 3), a frame shows the world behind only where nothing nearer than it stands at
    // the place it is read from. Where neither does - the road beside a turning car that the car covered in BOTH frames
    // - nobody saw what is there: the world around, its colour (above), as DLSS-G and FSR3 fill it. Read from the frame
    // before all the same, it was that car's front, pale, a second time (capture 08:49:18).
    bool unseen = false;
    bool hidBehind = false;    // r119: the frame after hides it (behind something), the frame before is read
    // (Both read from inside the picture only: at a screen's edge in a turn the frame off the picture says nothing, and
    // the other frame is the one - the fill there was a grey band through the strip.)
    if (hole && behind && onA && onB)
    {
        // (r112: by motion - see LikeOccluder; the frame before's own vectors where they are known, else its depth.)
        const float bg = float(bgNear - 1u) / kKey;
        const bool hidA = velBeforeOk ? HiddenBy(WentBefore(uvA * size), inBefore, bg, occWent, bgWent)
                                              : (inBefore >= 0.0f && ClearlyNearer(inBefore, bg));
        const bool hidB = HiddenBy(WentAt(uvB * size), hasDepth > 0.5f ? inAfter : -1.0f, bg, occWent, bgWent);
        seeA = !hidA;
        seeB = !hidB;
        unseen = hidA && hidB;
        hidBehind = hidB && !hidA;
        if (debugView > 2.5f) { Out[p] = float4(hidA ? 1 : 0, hidB ? 1 : 0, 1, 1); return; }   // (offline: SMFG_DEBUG=3)
    }
    if (debugView > 2.5f) { Out[p] = float4(0.15f, 0.15f, hole ? 0.4f : 0.0f, 1); return; }
)hlsl" R"hlsl(
    bool usedFlow = false;
    // r111 (r120: before the frames are chosen, wherever the place is not uncovered - one frame alone read by the
    // game's vector drew a light band of road where a bumper's shadow stands): where the two frames read by the game's vector disagree, the picture's own motion of the pair (CSFlow) -
    // if read by it they agree clearly better, it is the way of what is here (a shadow going with its car over a road
    // whose vectors stand still: two shadows, a pale one each side, where the frames were laid over each other).
    if (hasFlow > 0.5f && !hole)
    {
        // (r120: and only where the game's way is wrong HERE - the frames read by it disagree, judged over five places
        // 3 px apart, not one: on a road's grain one place disagrees and the next not (r114's cloud of dots); with no
        // test at all, a fast turn's every block "set right" by the picture's own motion tore the world (08:37:21).)
        float apartAround = 0.0f;
        [unroll] for (int k = 0; k < 5; ++k)
        {
            const float2 o = k == 0 ? float2(0, 0) : k == 1 ? float2(-3, 0) : k == 2 ? float2(3, 0) : k == 3 ? float2(0, -3) : float2(0, 3);
            const float3 ga = Before.SampleLevel(Lin, saturate(uvA + o / size), 0).rgb;
            const float3 gb = After.SampleLevel(Lin, saturate(uvB + o / size), 0).rgb;
            apartAround += dot(abs(ga - gb), float3(0.299f, 0.587f, 0.114f)) / 5.0f;
        }
        const float gameWrong = saturate((apartAround - 0.02f) * 30.0f);
        if (gameWrong > 0.0f)
        {
            // (r120: no choice place by place any more - r114 took, of this block's way and its four neighbours',
            // whichever the two frames agreed on best at each place: on a road's grain each place another, a cloud
            // of dots under a car's bumper, a new cloud each frame (capture 11:49:24). Now the ways of the blocks the
            // picture's motion set right, bilinear between the four around, and how much of them by how many of the
            // four were set right - smooth from place to place and from frame to frame.)
            const int2 fsize = int2(((uint)outW + 3u) / 4u, ((uint)outH + 3u) / 4u);
            // (5 x 5 blocks round, tent-weighted over 10 px: a block at a shadow's edge holds the bumper above it and
            // is not set right itself - with four, a light band of road under the bumper, where its shadow is.)
            const float2 fp = (float2(p) + 0.5f) / 4.0f - 0.5f;
            const int2 f0 = int2(round(fp));
            float2 fsum = float2(0.0f, 0.0f);
            float fw = 0.0f, ftot = 0.0f;
            [unroll] for (int k = 0; k < 25; ++k)
            {
                const int2 blk = clamp(f0 + int2(k % 5 - 2, k / 5 - 2), int2(0, 0), fsize - 1);
                const float2 dd = abs(float2(f0 + int2(k % 5 - 2, k / 5 - 2)) - fp) / 2.5f;
                const float w = saturate(1.0f - dd.x) * saturate(1.0f - dd.y);
                const float2 f = Flow.Load(int3(blk, 0));
                ftot += w;
                if (all(abs(f - WentAt((float2(blk) + 0.5f) * 4.0f)) <= 1.5f)) continue;
                fsum += f * w;
                fw += w;
            }
            if (fw > 0.05f)
            {
                const float2 f = fsum / fw;
                const float2 fa = (float2(p) + 0.5f - moment * f) / size, fb = (float2(p) + 0.5f + (1.0f - moment) * f) / size;
                // (and only as far as the frames read by it agree clearly better than by the game's - over the same five
                // places: on a turning car's white door the picture's way of the mirror beside it laid dark smudges.)
                float apartFlow = 0.0f;
                [unroll] for (int k2 = 0; k2 < 5; ++k2)
                {
                    const float2 o = k2 == 0 ? float2(0, 0) : k2 == 1 ? float2(-3, 0) : k2 == 2 ? float2(3, 0) : k2 == 3 ? float2(0, -3) : float2(0, 3);
                    const float3 qa = Before.SampleLevel(Lin, saturate(fa + o / size), 0).rgb;
                    const float3 qb = After.SampleLevel(Lin, saturate(fb + o / size), 0).rgb;
                    apartFlow += dot(abs(qa - qb), float3(0.299f, 0.587f, 0.114f)) / 5.0f;
                }
                const float better = saturate((apartAround * 1.0f - apartFlow) * 25.0f);
                const float amount = saturate(1.6f * fw / max(ftot, 1e-4f)) * gameWrong * better;
                if (all(fa >= 0.0f) && all(fa <= 1.0f) && all(fb >= 0.0f) && all(fb <= 1.0f))
                {
                    a = lerp(a, Before.SampleLevel(Lin, fa, 0).rgb, amount);
                    b = lerp(b, After.SampleLevel(Lin, fb, 0).rgb, amount);
                    usedFlow = amount > 0.5f;
                    if (usedFlow) { seeA = true; seeB = true; }   // (both read along the picture's own way)
                }
            }
        }
    }
    float share;
    if (seeA && seeB)
    {
        share = moment;
        // They show different things all the same - never the two laid over each other. A place a pixel of the frame
        // after landed on: that frame's (it IS the pixel carried here; the frame before's is only where the vector says
        // it came from, and that is the one that is wrong when they differ - the second weapon, the second car). An
        // uncovered place has no pixel of its own: the frame nearer in time.
        // An uncovered place is one no pixel of the frame after landed on: hidden in the frame after, seen in the frame
        // before - so the frame before's (the frame nearer in time took, past the middle, the car that hides it there).
        const float apart = dot(abs(a - b), float3(0.299f, 0.587f, 0.114f));
        // (r112: from 0.02, fully by 0.06 - two frames a little out of line laid over each other ARE the double image:
        // the side of a car seen from a turning camera, its door and mirror twice and pale (capture 08:59:20). Until
        // r111 they were laid over each other up to 0.13 apart.)
        // (r119: an uncovered place that both frames show, and differently: the one nearer in colour to the world round
        // about, softly - the frame before alone (as until r118) drew a car's window glass, which gives no depth and no
        // way of its own, as a pale wedge where the road is (capture 08:49:18).)
        float holeShare = 0.0f;
        if (hole && apart > 0.02f && debugView < 1.5f)
        {
            float hits;
            const float3 around = RingFill(p, float(mine) * 1.05f + 2.0f, moment, hits);
            if (hits > 0.0f)
            {
                const float3 da3 = abs(a - around), db3 = abs(b - around);
                const float da = max(da3.r, max(da3.g, da3.b)), db = max(db3.r, max(db3.g, db3.b));
                holeShare = saturate(0.5f + (da - db) * 5.0f);
            }
        }
        share = lerp(share, hole ? holeShare : 1.0f, saturate((apart - 0.02f) * 25.0f));
    }
    else if (seeA) share = 0.0f;
    else if (seeB) share = 1.0f;
    else
    {
        // Neither: the one whose surface there is nearer to this one in depth.
        const float offA = inBefore < 0.0f ? 1.0f : abs(inBefore - own);
        share = offA <= abs(inAfter - own) ? 0.0f : 1.0f;
        // (r109: never a frame read off its picture - a clamped sample is its edge's column drawn out.)
        if (!onB && onA) share = 0.0f;
        if (!onA && onB) share = 1.0f;
    }
    // r111: a place neither frame shows - the world's colour at the NEAREST place around where it was landed on, the
    // nearest ring of eight that finds it (2 to 64 px) - the road's own grain, carried on a little; the grid's
    // tent-weighted mean of 32 px cells (r110) was a pale blurred patch beside the car, seen as such in motion; the car
    // read by its own way (tried) drew it wider, its lamps twice.
    float3 made = lerp(a, b, share);
    // r119: uncovered behind something that the frame after hides and the frame before is read for - the frame before
    // shows the world there, as a rule, close in colour to the world round about. Clearly unlike it, it is as a rule the
    // covering thing's own part that gives neither depth nor way of its own - a car's window glass, its tint drawn as a
    // pale wedge where the road is (capture 08:49:18). By how unlike, the world round about's colour instead: softly.
    if (hidBehind && debugView < 1.5f)
    {
        float hits;
        const float3 around = RingFill(p, float(mine) * 1.05f + 2.0f, moment, hits);
        if (hits > 0.0f)
        {
            const float3 d = abs(made - around);
            const float unlike = saturate((max(d.r, max(d.g, d.b)) - 0.10f) / 0.20f);
            made = lerp(made, around, unlike);
        }
    }
    if (unseen)
    {
        if (fillW > 1e-3f) made = fill / fillW;
        if (debugView < 1.5f)
        {
            // (r119: RingFill - sixteen ways round at 2 - 16 px. The nearest of eight rays (r111) took a mirror's or a
            // road line's colour, another each place: hard shards beside a turning car, a new set each frame.)
            float hits;
            const float3 near = RingFill(p, float(mine) * 1.05f + 2.0f, moment, hits);
            if (hits > 0.0f) made = near;
        }
    }
    // (tools\capture\smfg_offline with SMFG_DEBUG=1 only - the engine sets 0: which way each place was made. Red an
    // uncovered place, green both frames, blue the frame before only, yellow the frame after only, magenta neither;
    // bright the frame after's share, dark the frame before's.)
    if (debugView > 0.5f && debugView < 1.5f)
    {
        const float3 kind = usedFlow ? float3(1, 0, 1) : unseen ? float3(1, 1, 1) : hole ? float3(1, 0, 0) : (seeA && seeB) ? float3(0, 1, 0) : seeA ? float3(0, 0.4f, 1) : seeB ? float3(1, 1, 0) : float3(1, 0, 1);
        Out[p] = float4(kind * (0.35f + 0.65f * share), 1.0f);
        return;
    }
    if (hasShown > 0.5f)
    {
        // NODIX r106 - the HUD, and only the HUD, kept where it stands. Until now the frame in between was made of the
        // two HUDless pictures alone and the real frame's whole difference from its HUDless picture was laid over it
        // unmoved (CSUiComposite). That difference is not the HUD alone: the hands, the weapon, the game's motion blur
        // and grain are in it as well - laid unmoved on a world that moved, they were the torn pieces of street around
        // the weapon, the band across the hands and the dark blots on the road in fast turns. Now everything is made
        // from the real frames as shown, carried by the same motion; the HUDless pictures only where the HUD is: a
        // difference from the HUDless picture at this very place in BOTH real frames (a HUD does not move with the
        // world; what moves is in one of them only). There the world comes from the HUDless pair and the HUD of the
        // nearer real frame is laid on it unmoved - its own pixel where it is strong and stands still (text, numbers).
        // (r108: r106-r107 made the world from the frames as shown - with the HUD in them, and the HUD went with the
        // world wherever the mask was not: "THE RIDE" and the key hints twice over in a turn. The world is the HUDless
        // pair's again, everywhere; the HUD is the mask's.)
        const int3 at = int3(p, 0);
        const float3 shownA = ShownBefore.Load(at).rgb, shownB = ShownAfter.Load(at).rgb;
        const float3 hudA = shownA - Before.Load(at).rgb;
        const float3 hudB = shownB - After.Load(at).rgb;
        // (r107: from the mask of the pair - in r106 this place's own difference alone, over 0.03 in both frames:
        // a glyph's soft edge and a see-through panel fell under it and went with the world, "the HUD moves".)
        const float hud = HudMask.Load(at);
        const bool afterSide = moment >= 0.5f;
        const float3 near = afterSide ? hudB : hudA;
        const float3 dn = abs(near);
        const float strong = saturate((max(dn.r, max(dn.g, dn.b)) - 0.08f) / 0.20f);
        const float3 still = abs(shownB - shownA);
        const float standing = 1.0f - saturate((max(still.r, max(still.g, still.b)) - 0.03f) * 10.0f);
        // (r109: a strong HUD - the minimap, a panel - is the nearer real frame's own pixel, moving or not: the world
        // made in between plus its difference from the HUDless picture was the world's pieces in the minimap.)
        const float3 kept = lerp(saturate(made + near), afterSide ? shownB : shownA, max(strong, standing * saturate(strong * 4.0f)));
        // r113: a marker over a place in the world ("80M", a quest's sign) is HUD in each real frame but not at the same
        // place in both - not the mask's - and the world made of the HUDless pictures had none: it was in the real
        // frames only, a flicker at 6X. The nearer real frame's HUD read where its world is read from, carried with
        // that world; never where the mask is at that place (the HUD that stands still would be carried with the world
        // too: r106's second "THE RIDE").
        {
            const float2 from = afterSide ? uvB : uvA;
            const float3 h2 = afterSide ? ShownAfter.SampleLevel(Lin, saturate(from), 0).rgb - After.SampleLevel(Lin, saturate(from), 0).rgb
                                        : ShownBefore.SampleLevel(Lin, saturate(from), 0).rgb - Before.SampleLevel(Lin, saturate(from), 0).rgb;
            const float3 d2 = abs(h2);
            const float maskThere = HudMask.Load(int3(clamp(int2(from * size), int2(0, 0), int2(size) - 1), 0));
            const bool onFrom = all(from >= 0.0f) && all(from <= 1.0f);
            const float markerAmount = onFrom ? saturate((max(d2.r, max(d2.g, d2.b)) - 0.08f) / 0.20f) * saturate(1.0f - 2.0f * maskThere) : 0.0f;
            made = lerp(made, saturate(made + h2), markerAmount);
        }
        made = lerp(made, kept, hud);
    }
    Out[p] = float4(made, 1.0f);
}

// r107, the HUD of a pair (CSHudMask): where the real frame differs from its HUDless picture in BOTH real frames at
// the same place - lower than r106 (0.02: soft edges, see-through panels) - and two pixels around such a place, so
// that a glyph is kept whole with its glow. What moves with the world (a marker over a place, the game's blur and
// grain) differs in one of the two frames at a place only, and is made from the moving frames.
RWTexture2D<float> MaskOut : register(u0);

float HudCore(int2 q)
{
    const int3 at = int3(clamp(q, int2(0, 0), int2(outW, outH) - 1), 0);
    const float3 dA = abs(ShownBefore.Load(at).rgb - Before.Load(at).rgb);
    const float3 dB = abs(ShownAfter.Load(at).rgb - After.Load(at).rgb);
    const float a = saturate((max(dA.r, max(dA.g, dA.b)) - 0.02f) / 0.06f);
    const float b = saturate((max(dB.r, max(dB.g, dB.b)) - 0.02f) / 0.06f);
    return min(a, b);
}

[numthreads(8, 8, 1)]
void CSHudMask(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)outW || id.y >= (uint)outH) return;
    const int2 p = int2(id.xy);
    float m = HudCore(p);
    [unroll] for (int k = 0; k < 8; ++k)
    {
        const int2 dir = int2(k == 0 || k == 3 || k == 5 ? -1 : (k == 1 || k == 6 ? 0 : 1), k < 3 ? -1 : (k < 5 ? 0 : 1));
        m = max(m, HudCore(p + dir));
        m = max(m, 0.8f * HudCore(p + dir * 2));
    }
    MaskOut[id.xy] = m;
}
)hlsl" R"hlsl(
// r111, the picture's own motion (CSFlow) - once a pair, a vector each 4 x 4 pixels: where the game's vector does
// not explain the two frames (a shadow that goes with its car over a road whose vectors stand still, a reflection,
// smoke), the way that does, of a few the game itself offers - the vectors of what is around and nearer
// (24, 64 and 160 px off, eight ways: a shadow lies beside the car that casts it and moves as the car does) - each
// tried over a 16 x 16 px window (the verification of round 102 looked at 3 x 3 and took a window's pattern one
// period off for its motion: a mosaic), then put right by a pixel or two. Kept only where it explains the frames
// clearly better; else the game's own. Output pixels, the way from the frame before to the frame after (as Went).
RWTexture2D<float2> FlowOut : register(u0);

float LumaAt(Texture2D<float4> t, float2 px)
{
    return dot(t.SampleLevel(Lin, saturate(px / float2(outW, outH)), 0).rgb, float3(0.299f, 0.587f, 0.114f));
}

float FlowCost(float2 c, float2 v)
{
    float e = 0.0f;
    [unroll] for (int j = 0; j < 4; ++j)
        [unroll] for (int i = 0; i < 4; ++i)
        {
            const float2 o = (float2(i, j) - 1.5f) * 4.0f;
            // (r114: from the middle, half the way each side - as a frame in between reads the two. Read from the frame
            // after the whole way back, the road beside a shadow standing with its car "fitted" the road's own way, and
            // the frame in between - half a way to the shadow - drew the shadow out over it.)
            e += abs(LumaAt(After, c + o + 0.5f * v) - LumaAt(Before, c + o - 0.5f * v));
            // (and near either end, as the first and the last frames in between read them: the middle alone left the
            // first frame of a 6X pair a pale patch beside the shadow.)
            e += abs(LumaAt(After, c + o + 0.85f * v) - LumaAt(Before, c + o - 0.15f * v));
            e += abs(LumaAt(After, c + o + 0.15f * v) - LumaAt(Before, c + o - 0.85f * v));
        }
    return e / 48.0f;
}

int2 TexelOf(float2 px)
{
    return int2(min(max(px, 0.0f) / float2(outW, outH) * float2(mvW, mvH), float2(mvW, mvH) - 1.0f));
}

[numthreads(8, 8, 1)]
void CSFlow(uint3 id : SV_DispatchThreadID)
{
    const uint fw = ((uint)outW + 3u) / 4u, fh = ((uint)outH + 3u) / 4u;
    if (id.x >= fw || id.y >= fh) return;
    const float2 c = (float2(id.xy) + 0.5f) * 4.0f;
    const float2 game = Went(TexelOf(c));
    const float gameCost = FlowCost(c, game);
    float2 best = game;
    float bestCost = gameCost;
    // (Only the ways of things NEARER the camera than this place: a shadow lies on what is behind its caster and goes
    // as the caster goes. No motion at all, and anything else's way, read on the car itself, took a lit spot on its
    // back for its motion and wiped out the badge there (capture 08:49:18).)
    const float own = Closeness(c / float2(outW, outH));
    // (r120: not where the game's own way is over 220 px a pair - in a turn that fast a window's or a wall's pattern
    // matches one period off as well as its own way, and a turn round a car (08:37:21) was torn to pieces; a shadow
    // going with its car over a road is tens of px.)
    if (gameCost > 0.025f && hasDepth > 0.5f && length(game) < 220.0f)
    {
        // (r118: and no motion at all - a car the camera follows stands still on the screen, and so does its shadow, over
        // a road that runs by: the shadow's way IS none, and without it the frames in between drew the shadow 45 px
        // short of the real frames', a shadow that shrank and grew 30 - 40 times a second (capture 10:29:26).)
        {
            const float e = FlowCost(c, float2(0.0f, 0.0f));
            if (e < bestCost) { bestCost = e; best = float2(0.0f, 0.0f); }
        }
        // (r114: seven distances - the far edge of a car's shadow in the sun lies 100 - 250 px from the car's body:
        // at three, half the blocks there found no car, and the shadow's edge came out jagged; capture 09:39:24.)
        const float radii[7] = {16.0f, 32.0f, 64.0f, 96.0f, 128.0f, 192.0f, 256.0f};
        // (Sixteen ways round, not eight: from much of a shadow's edge the eight rays passed beside the car. Each way
        // that is not one tried already - a car's body found by many rays is its one way - is tried once.)
        float2 tried[4] = {game, game, game, game};
        uint triedN = 0u;
        [loop] for (int r = 0; r < 7; ++r)
        {
            [loop] for (int k = 0; k < 16; ++k)
            {
                float sn, cs;
                sincos(float(k) * 0.39269908f, sn, cs);
                const float2 q = c + float2(cs, sn) * radii[r];
                // (r114: and going clearly otherwise - 10 px: the parts of a turning car go a few px each their own way,
                // and one part's way taken for another's broke its badge; a shadow on a road goes tens of px otherwise.)
                if (!Nearer(Closeness(q / float2(outW, outH)), own)) continue;
                const float2 v = Went(TexelOf(q));
                bool seen = length(v - game) < 10.0f || all(abs(v - best) < 1.0f);
                [unroll] for (uint t = 0u; t < 4u; ++t) seen = seen || (t < triedN && all(abs(v - tried[t]) < 1.0f));
                if (seen) continue;
                tried[triedN % 4u] = v;
                triedN = min(triedN + 1u, 4u);
                const float e = FlowCost(c, v);
                if (e < bestCost) { bestCost = e; best = v; }
            }
        }
        // put right: a pixel or two each way, twice - only a way found otherwise (r114: the game's own, put right by a
        // pixel, made a car's badge and its little screen a pixel's mosaic)
        [unroll] for (int step = 2; step >= 1 && any(best != game); --step)
        {
            const float2 from = best;
            [unroll] for (int k = 0; k < 4; ++k)
            {
                const float2 d = float2(k == 0 ? -1.0f : k == 1 ? 1.0f : 0.0f, k == 2 ? -1.0f : k == 3 ? 1.0f : 0.0f) * float(step);
                const float e = FlowCost(c, from + d);
                if (e < bestCost) { bestCost = e; best = from + d; }
            }
        }
    }
    FlowOut[id.xy] = bestCost < gameCost * 0.6f - 0.005f ? best : game;
}

// r117, a cut (CSCutClear, CSCutScore) - once a pair: of 128 x 72 places of the frame after, how many the frame before
// does not show where the game's vector says it was (a tenth of the brightness and more off). A turn however fast is
// explained by its vectors; a camera that jumps to another view is not - and four frames in between were made of two
// pictures that have nothing to do with each other (the owner's capture 10:15:03, its last pair). Counted on the card
// and read there by CSGameDraw: over half of them, the frame in between is the nearer real frame, as it is.
RWBuffer<uint> CutOut : register(u0);

[numthreads(1, 1, 1)]
void CSCutClear(uint3 id : SV_DispatchThreadID)
{
    // (r118: [1] the pair before's count - a pair after a cut has a frame before whose own vectors span the cut.)
    CutOut[1] = CutOut[0];
    CutOut[0] = 0u;
}

[numthreads(8, 8, 1)]
void CSCutScore(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= 128u || id.y >= 72u) return;
    const float2 q = (float2(id.xy) + 0.5f) / float2(128.0f, 72.0f) * float2(outW, outH);
    const int2 texel = int2(min(q / float2(outW, outH) * float2(mvW, mvH), float2(mvW, mvH) - 1.0f));
    const float2 from = q - Went(texel);
    const float la = dot(After.SampleLevel(Lin, q / float2(outW, outH), 0).rgb, float3(0.299f, 0.587f, 0.114f));
    const float lb = dot(Before.SampleLevel(Lin, saturate(from / float2(outW, outH)), 0).rgb, float3(0.299f, 0.587f, 0.114f));
    if (abs(la - lb) > 0.1f) InterlockedAdd(CutOut[0], 1u);
}
)hlsl" R"hlsl(

// ---- The verification (OptiGameVerify): every game vector against the two real frames, before any generator.
// A game's vectors are not always the motion of what is drawn: Cyberpunk's first-person weapon (and a car driven in
// third person) stands on the screen while its vectors carry the camera's turn - a generator that trusts them draws
// the weapon twice, as DLSS-G did here. Each motion texel's vector is tried against the frames (3x3 looks two pixels
// apart, colours), beside no motion at all and the vectors four texels around; one of those that explains the two
// frames clearly better (60% of the error and less) takes its place - as an image-based generator (XeSS) does with
// its own flow. Written in the game's own units (as Vel), so every generator reads it as it read the game's.
RWTexture2D<float2> Fixed : register(u2);

float3 ColourAt(Texture2D<float4> t, float2 px)
{
    return t.SampleLevel(Lin, saturate(px / float2(outW, outH)), 0).rgb;
}

// How badly `went` (frame before -> after, output pixels) explains the frame after's pixels around q.
float Fit(float2 q, float2 went)
{
    float e = 0.0f;
    [unroll] for (int j = -1; j <= 1; ++j)
        [unroll] for (int i = -1; i <= 1; ++i)
        {
            const float2 o = float2(i, j) * 2.0f;
            const float3 d = abs(ColourAt(After, q + o) - ColourAt(Before, q + o - went));
            e += d.r + d.g + d.b;
        }
    return e / 27.0f;
}

[numthreads(8, 8, 1)]
void CSGameVerify(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)mvW || id.y >= (uint)mvH) return;
    const float2 per = float2(outW / mvW, outH / mvH);
    const float2 q = (float2(id.xy) + 0.5f) * per;
    const float2 game = Went(int2(id.xy));
    const float gameErr = Fit(q, game);
    float2 best = game;
    float bestErr = gameErr;
    // No motion at all: what stands on the screen (a weapon, the player's car, a HUD) while the world goes by.
    {
        const float e = Fit(q, float2(0.0f, 0.0f));
        if (e < bestErr) { bestErr = e; best = float2(0.0f, 0.0f); }
    }
    // (r108: the vectors around are no longer tried. In a turn of 130 - 280 px a pair (engine.log), a row of windows or
    // a billboard's pattern fitted a neighbour's vector one pattern further as well as its own - each place took
    // another, and the frame in between was a mosaic of blocks.)
    const bool neighbours = false;
    // The vectors around: an edge where the game's own are a texel out.
    // (r107: only of the same surface - as near the camera as this place, within a twentieth. In the open sky, where
    // every vector fits as well as any, a building's edge took the vector of the sky beside it and its pixels were
    // carried out into the sky: dark flecks in the white.)
    const float ownNear = Closeness((float2(id.xy) + 0.5f) / float2(mvW, mvH));
    [unroll] for (int k = 0; k < 4; ++k)
    {
        const int2 dir = k == 0 ? int2(-4, 0) : k == 1 ? int2(4, 0) : k == 2 ? int2(0, -4) : int2(0, 4);
        const int2 at = clamp(int2(id.xy) + dir, int2(0, 0), int2(mvW, mvH) - 1);
        const float otherNear = Closeness((float2(at) + 0.5f) / float2(mvW, mvH));
        if (!neighbours || (hasDepth > 0.5f && abs(otherNear - ownNear) > 0.05f * max(ownNear, otherNear) + 0.00002f)) continue;
        const float2 c = Went(at);
        const float e = Fit(q, c);
        if (e < bestErr) { bestErr = e; best = c; }
    }
    const float2 chosen = bestErr < gameErr * 0.5f - 0.01f ? best : game;
    Fixed[id.xy] = -chosen / (float2(scaleX, scaleY) * per);
}

// ---- The HUD over a frame in between made from the game's HUDless pictures (OptiUiComposite), as DLSS-G keeps it.
// Before / After: the two real frames as shown; Vel / Dep (here): their HUDless pictures, the same size; Out: the
// frame in between, read and written. What the game drew after its HUDless picture - its HUD - is the real frame
// less that picture: laid over the frame in between as it is (a see-through HUD over the world, the world moving as
// made); and where it is strong AND stands still from one real frame to the next (text, a minimap, numbers), the real
// frame's own pixel. The game's effects drawn after its HUDless picture (chromatic aberration at the screen's edges)
// go by with the world: never "standing", never shown unmoved - only their faint difference is laid on.
[numthreads(8, 8, 1)]
void CSUiComposite(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)outW || id.y >= (uint)outH) return;
    const int3 at = int3(id.xy, 0);
    const bool afterSide = moment >= 0.5f;
    const float3 shown = afterSide ? After.Load(at).rgb : Before.Load(at).rgb;
    const float3 clean = afterSide ? Dep.Load(at).rgb : Vel.Load(at).rgb;
    const float3 hud = shown - clean;
    const float3 d = abs(hud);
    const float amount = saturate((max(d.r, max(d.g, d.b)) - 0.08f) / 0.20f);
    const float3 still = abs(After.Load(at).rgb - Before.Load(at).rgb);
    const float standing = 1.0f - saturate((max(still.r, max(still.g, still.b)) - 0.03f) * 10.0f);
    const float3 made = Out[id.xy].rgb;
    Out[id.xy] = float4(lerp(saturate(made + hud), shown, amount * standing), 1.0f);
}

// ---- The check (engine.log "[mv-check]"): which reading of the game's vectors explains the two real frames.
// For a grid of places of the frame after (outW x outH), how far its pixel is from the frame before's at the place
// each reading says it came from: 0 not moved, 1 the vector as given, 2 turned round, 3 half of it, 4 twice it.
// Sums[0..4]: the error of each (x1000, summed); Sums[5]: places that move more than two pixels; Sums[6]: their
// movement, pixels x10, summed.
RWBuffer<uint> Sums : register(u0);

[numthreads(64, 1, 1)]
void CSMvClear(uint3 id : SV_DispatchThreadID)
{
    if (id.x < 8) Sums[id.x] = 0u;
}

[numthreads(8, 8, 1)]
void CSMvCheck(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= 128u || id.y >= 72u) return;
    const float2 p = (float2(id.xy) + 0.5f) / float2(128.0f, 72.0f) * float2(outW, outH);
    const int2 texel = int2(min(p / float2(outW, outH) * float2(mvW, mvH), float2(mvW, mvH) - 1.0f));
    const float2 back = -Went(texel);                  // where the frame after's pixel was in the frame before
    const float3 after = After.SampleLevel(Lin, p / float2(outW, outH), 0).rgb;
    const float k[5] = { 0.0f, 1.0f, -1.0f, 0.5f, 2.0f };
    [unroll] for (int i = 0; i < 5; ++i)
    {
        const float3 before = Before.SampleLevel(Lin, saturate((p + k[i] * back) / float2(outW, outH)), 0).rgb;
        InterlockedAdd(Sums[i], uint(dot(abs(after - before), float3(0.299f, 0.587f, 0.114f)) * 1000.0f));
    }
    // (t3 in the check: the verified vectors, as OptiGameVerify wrote them - Sums[7].)
    {
        const float2 fixedBack = Dep.Load(int3(texel, 0)).xy * float2(scaleX, scaleY) * float2(outW / mvW, outH / mvH);
        const float3 before = Before.SampleLevel(Lin, saturate((p + fixedBack) / float2(outW, outH)), 0).rgb;
        InterlockedAdd(Sums[7], uint(dot(abs(after - before), float3(0.299f, 0.587f, 0.114f)) * 1000.0f));
    }
    const float moved = length(back);
    if (moved > 2.0f)
    {
        InterlockedAdd(Sums[5], 1u);
        InterlockedAdd(Sums[6], uint(moved * 10.0f));
    }
}
)hlsl";

static struct OptiGamePipe
{
    winrt::com_ptr<ID3D12RootSignature> root;
    winrt::com_ptr<ID3D12PipelineState> clear, scatterNear, scatterMove, draw, mvClear, mvCheck, verify, uiComposite, hudMask;
    // r107: the HUD mask of the pair (CSHudMask), NON_PIXEL_SHADER_RESOURCE at rest; valid for the pair it was made for.
    winrt::com_ptr<ID3D12Resource> mask;
    bool maskValid = false;
    // r111: the picture's own motion of the pair (CSFlow), a quarter of the size each way, NON_PIXEL_SHADER_RESOURCE.
    winrt::com_ptr<ID3D12PipelineState> flowPso;
    // r117: the cut count of the pair (4 uints, R32_UINT; NON_PIXEL_SHADER_RESOURCE at rest) and its passes.
    winrt::com_ptr<ID3D12PipelineState> cutClear, cutScore;
    winrt::com_ptr<ID3D12Resource> cut;
    winrt::com_ptr<ID3D12Resource> flow;
    bool flowValid = false;
    // The verified vectors (OptiGameVerify), the motion texture's size, NON_PIXEL_SHADER_RESOURCE at rest.
    winrt::com_ptr<ID3D12Resource> fixedVel;
    UINT fixedW = 0, fixedH = 0;
    winrt::com_ptr<ID3D12DescriptorHeap> heap;
    winrt::com_ptr<ID3D12Resource> landKey, landMove;
    // The check ([mv-check]): its sums on the card and a ring of read-back copies (read four frames later).
    winrt::com_ptr<ID3D12Resource> sums, sumsBack;
    UINT checkTurn = 0;
    ULONGLONG checkTold = 0;
    UINT64 checkTotals[8] = {};
    UINT checkFrames = 0;
    UINT w = 0, h = 0, slot = 0;
    bool ready = false, failed = false;
} g_game;

static struct OptiNativePipeState
{
    winrt::com_ptr<ID3D12RootSignature> root;
    winrt::com_ptr<ID3D12PipelineState> velToWork, velToNet, depthToWork, hudMarks, hudMap, toClean;
    winrt::com_ptr<ID3D12DescriptorHeap> heap;
    UINT slot = 0;
    bool ready = false;
    bool failed = false;
} g_opti_pipe;

static void OptiNativePipeRelease()
{
    g_opti_pipe.velToWork = nullptr;
    g_opti_pipe.velToNet = nullptr;
    g_opti_pipe.depthToWork = nullptr;
    g_opti_pipe.hudMarks = nullptr;
    g_opti_pipe.hudMap = nullptr;
    g_opti_pipe.toClean = nullptr;
    g_opti_pipe.root = nullptr;
    g_opti_pipe.heap = nullptr;
    g_opti_pipe.slot = 0;
    g_opti_pipe.ready = false;
    g_opti_pipe.failed = false;
    g_game = OptiGamePipe {};
}

static bool OptiNativePipeReady()
{
    if (g_opti_pipe.ready)
        return true;
    if (g_opti_pipe.failed || lfCore.device == nullptr)
        return false;

    D3D12_DESCRIPTOR_RANGE ranges[2] = {
        { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0 },
        { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 2 }
    };
    D3D12_ROOT_PARAMETER params[2] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = 12;
    params[0].Constants.ShaderRegister = 0;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 2;
    params[1].DescriptorTable.pDescriptorRanges = ranges;

    D3D12_STATIC_SAMPLER_DESC sampler = {};
    sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxAnisotropy = 1;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;

    D3D12_ROOT_SIGNATURE_DESC rdesc = { 2, params, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE };
    winrt::com_ptr<ID3DBlob> sig, err;
    if (FAILED(D3D12SerializeRootSignature(&rdesc, D3D_ROOT_SIGNATURE_VERSION_1, sig.put(), err.put())) ||
        FAILED(lfCore.device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                                  IID_PPV_ARGS(g_opti_pipe.root.put()))))
    {
        g_opti_pipe.failed = true;
        return false;
    }

    auto buildPso = [&](const char* entry, winrt::com_ptr<ID3D12PipelineState>& outPso) -> bool {
        winrt::com_ptr<ID3DBlob> code, cErr;
        if (FAILED(CachedCompile(kOptiNativeHlsl, sizeof(kOptiNativeHlsl) - 1, "opti-native.hlsl", nullptr, nullptr,
                                 entry, "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, code.put(), cErr.put())))
            return false;
        D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc = {};
        psoDesc.pRootSignature = g_opti_pipe.root.get();
        psoDesc.CS = { code->GetBufferPointer(), code->GetBufferSize() };
        return SUCCEEDED(lfCore.device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(outPso.put())));
    };

    if (!buildPso("CSVelocityToWork", g_opti_pipe.velToWork) ||
        !buildPso("CSVelocityToMsmNet", g_opti_pipe.velToNet) ||
        !buildPso("CSDepthToWork", g_opti_pipe.depthToWork) ||
        !buildPso("CSHudMarks", g_opti_pipe.hudMarks) ||
        !buildPso("CSHudMap", g_opti_pipe.hudMap) ||
        !buildPso("CSHudlessToClean", g_opti_pipe.toClean))
    {
        OptiNativePipeRelease();
        g_opti_pipe.failed = true;
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC hdesc = {
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kOptiTables * 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0
    };
    if (FAILED(lfCore.device->CreateDescriptorHeap(&hdesc, IID_PPV_ARGS(g_opti_pipe.heap.put()))))
    {
        OptiNativePipeRelease();
        g_opti_pipe.failed = true;
        return false;
    }

    g_opti_pipe.ready = true;
    return true;
}

static void OptiBindAndDispatch(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pso,
                                ID3D12Resource* srv0, DXGI_FORMAT srv0Fmt,
                                ID3D12Resource* srv1, DXGI_FORMAT srv1Fmt,
                                ID3D12Resource* uav0, DXGI_FORMAT uav0Fmt,
                                ID3D12Resource* uav1, DXGI_FORMAT uav1Fmt,
                                const float constants[12], UINT dispatchW, UINT dispatchH)
{
    const UINT step = lfCore.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT baseIdx = (g_opti_pipe.slot % kOptiTables) * 4;
    g_opti_pipe.slot = (g_opti_pipe.slot + 1) % kOptiTables;

    D3D12_CPU_DESCRIPTOR_HANDLE cpu = g_opti_pipe.heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = g_opti_pipe.heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(baseIdx) * step;
    gpu.ptr += static_cast<UINT64>(baseIdx) * step;

    auto makeSrv = [&](ID3D12Resource* res, DXGI_FORMAT fmt, D3D12_CPU_DESCRIPTOR_HANDLE dst) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = fmt != DXGI_FORMAT_UNKNOWN ? fmt : DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        lfCore.device->CreateShaderResourceView(res, &sd, dst);
    };

    auto makeUav = [&](ID3D12Resource* res, DXGI_FORMAT fmt, D3D12_CPU_DESCRIPTOR_HANDLE dst) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
        ud.Format = fmt != DXGI_FORMAT_UNKNOWN ? fmt : DXGI_FORMAT_R16G16_FLOAT;
        ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        lfCore.device->CreateUnorderedAccessView(res, nullptr, &ud, dst);
    };

    D3D12_CPU_DESCRIPTOR_HANDLE at = cpu;
    makeSrv(srv0, srv0Fmt, at); at.ptr += step;
    makeSrv(srv1, srv1Fmt, at); at.ptr += step;
    makeUav(uav0, uav0Fmt, at); at.ptr += step;
    makeUav(uav1, uav1Fmt, at);

    ID3D12DescriptorHeap* heaps[] = { g_opti_pipe.heap.get() };
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(g_opti_pipe.root.get());
    list->SetPipelineState(pso);
    list->SetComputeRoot32BitConstants(0, 12, constants, 0);
    list->SetComputeRootDescriptorTable(1, gpu);
    list->Dispatch((dispatchW + 7) / 8, (dispatchH + 7) / 8, 1);
}

static bool OptiNativePreparePair(ID3D12GraphicsCommandList *list, UINT work_w, UINT work_h,
                                  ID3D12Resource *&out_mvecs, ID3D12Resource *depth_uav,
                                  NVSDK_NGX_DLSSG_Opt_Eval_Params &opt, float &out_expect_x, float &out_expect_y,
                                  bool &out_has_expect, bool &out_has_net_words)
{
    out_has_expect = false;
    out_has_net_words = false;

    if (!g_opti_frame.valid || list == nullptr)
        return false;

    if (g_opti_frame.hasExpectedShift)
    {
        out_expect_x = g_opti_frame.expectedShiftX;
        out_expect_y = g_opti_frame.expectedShiftY;
        out_has_expect = true;
    }

    opt.jitterOffset[0] = g_opti_frame.jitterX;
    opt.jitterOffset[1] = g_opti_frame.jitterY;
    // (The game's vectors as they are, resampled to the work size - not dilated by depth.)
    opt.motionVectorsDilated = false;
    // (The depth goes over as the game has it - CSDepthToWork no longer turns it round - and is said to be so.)
    opt.depthInverted = g_opti_frame.isInvertedDepth;
    if (g_opti_frame.reset)
        opt.reset = true;

    if (g_opti_frame.hasCamera)
    {
        opt.cameraNear = g_opti_frame.cameraNear;
        opt.cameraFar = g_opti_frame.cameraFar;
        opt.cameraFOV = g_opti_frame.cameraVFov;
        opt.cameraAspectRatio = g_opti_frame.cameraAspectRatio;
        for (int i = 0; i < 3; ++i)
        {
            opt.cameraUp[i] = g_opti_frame.cameraUp[i];
            opt.cameraRight[i] = g_opti_frame.cameraRight[i];
            opt.cameraFwd[i] = g_opti_frame.cameraFwd[i];
            opt.cameraPos[i] = g_opti_frame.cameraPos[i];
        }
        opt.orthoProjection = false;

        // The camera's projection, as OptiScaler's own DLSSG output makes it (DLSSG_Common.cpp): reverse-Z where the
        // depth is inverted. Left as the identity, DLSS-G had the game's near / far / FOV and a projection that was
        // none of them.
        float camNear = g_opti_frame.cameraNear, camFar = g_opti_frame.cameraFar;
        const float vFov = g_opti_frame.cameraVFov, aspect = g_opti_frame.cameraAspectRatio;
        if (camNear > 0.0f && std::isfinite(camFar) && vFov > 0.0001f && aspect > 0.0001f)
        {
            if (std::fabs(camFar - camNear) < 0.00001f)
                camFar += 1.0f;
            const float projNear = g_opti_frame.isInvertedDepth ? camFar : camNear;
            const float projFar = g_opti_frame.isInvertedDepth ? camNear : camFar;
            const DirectX::XMMATRIX viewToClip = DirectX::XMMatrixPerspectiveFovRH(vFov, aspect, projNear, projFar);
            const DirectX::XMMATRIX clipToView = DirectX::XMMatrixInverse(nullptr, viewToClip);
            DirectX::XMFLOAT4X4 a, b;
            DirectX::XMStoreFloat4x4(&a, viewToClip);
            DirectX::XMStoreFloat4x4(&b, clipToView);
            memcpy(opt.cameraViewToClip, &a, sizeof(a));
            memcpy(opt.clipToCameraView, &b, sizeof(b));
        }
    }

    if (!OptiNativePipeReady())
        return false;

    bool convertedMVs = false;
    if (g_opti_frame.velocity != nullptr && g_inproc_pipe.motion.gpu_tex != nullptr && work_w > 0 && work_h > 0)
    {
        const auto velDesc = g_opti_frame.velocity->GetDesc();
        const DXGI_FORMAT velSrvFmt = OptiResolveSrvFormat(velDesc.Format, false);
        const UINT velW = g_opti_frame.velocityWidth > 0 ? g_opti_frame.velocityWidth : static_cast<UINT>(velDesc.Width);
        const UINT velH = g_opti_frame.velocityHeight > 0 ? g_opti_frame.velocityHeight : velDesc.Height;

        const bool needVelBarrier = (g_opti_frame.velocityState & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) == 0;
        if (needVelBarrier)
        {
            auto b = Barrier(g_opti_frame.velocity, g_opti_frame.velocityState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            list->ResourceBarrier(1, &b);
        }

        if (!MsmSelected())
        {
            auto toUav = Barrier(g_inproc_pipe.motion.gpu_tex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            list->ResourceBarrier(1, &toUav);

            const float c[12] = {
                static_cast<float>(work_w), static_cast<float>(work_h),
                static_cast<float>(velW), static_cast<float>(velH),
                g_opti_frame.mvScaleX, g_opti_frame.mvScaleY,
                0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f
            };
            OptiBindAndDispatch(list, g_opti_pipe.velToWork.get(),
                                g_opti_frame.velocity, velSrvFmt,
                                nullptr, DXGI_FORMAT_R8G8B8A8_UNORM,
                                g_inproc_pipe.motion.gpu_tex, DXGI_FORMAT_R16G16_FLOAT,
                                nullptr, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                c, work_w, work_h);

            auto toSrv = Barrier(g_inproc_pipe.motion.gpu_tex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                 D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            list->ResourceBarrier(1, &toSrv);
            out_mvecs = g_inproc_pipe.motion.gpu_tex;
            convertedMVs = true;
        }
        // (Also with "Triangle Mesh" picked: with the game's own vectors its search is not needed - the pair goes the
        // blocks' way with the game's motion, lf_dlssg.inl.)
        else if (MsmReady(g_fg.full_w, g_fg.full_h, g_fg.format, FlowShare()) && g_msm.net_words != nullptr)
        {
            auto toUav = Barrier(g_msm.net_words.get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            list->ResourceBarrier(1, &toUav);

            const float c[12] = {
                static_cast<float>(g_msm.bw[0]), static_cast<float>(g_msm.bh[0]),
                static_cast<float>(velW), static_cast<float>(velH),
                g_opti_frame.mvScaleX, g_opti_frame.mvScaleY,
                static_cast<float>(g_msm.w), static_cast<float>(g_msm.h),
                0.0f, 0.0f, 0.0f, 0.0f
            };
            OptiBindAndDispatch(list, g_opti_pipe.velToNet.get(),
                                g_opti_frame.velocity, velSrvFmt,
                                nullptr, DXGI_FORMAT_R8G8B8A8_UNORM,
                                nullptr, DXGI_FORMAT_R16G16_FLOAT,
                                g_msm.net_words.get(), DXGI_FORMAT_R16G16B16A16_FLOAT,
                                c, g_msm.bw[0], g_msm.bh[0]);

            auto toSrv = Barrier(g_msm.net_words.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                 D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            list->ResourceBarrier(1, &toSrv);
            out_has_net_words = true;
            convertedMVs = true;
        }

        if (needVelBarrier)
        {
            auto b = Barrier(g_opti_frame.velocity, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, g_opti_frame.velocityState);
            list->ResourceBarrier(1, &b);
        }
    }

    if (!MsmSelected() && g_opti_frame.depth != nullptr && depth_uav != nullptr && work_w > 0 && work_h > 0)
    {
        const auto depDesc = g_opti_frame.depth->GetDesc();
        const DXGI_FORMAT depSrvFmt = OptiResolveSrvFormat(depDesc.Format, true);
        const UINT depW = g_opti_frame.depthWidth > 0 ? g_opti_frame.depthWidth : static_cast<UINT>(depDesc.Width);
        const UINT depH = g_opti_frame.depthHeight > 0 ? g_opti_frame.depthHeight : depDesc.Height;

        const bool needDepBarrier = (g_opti_frame.depthState & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) == 0;
        if (needDepBarrier)
        {
            auto b = Barrier(g_opti_frame.depth, g_opti_frame.depthState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            list->ResourceBarrier(1, &b);
        }

        auto toUav = Barrier(depth_uav, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, &toUav);

        const float c[12] = {
            static_cast<float>(work_w), static_cast<float>(work_h),
            static_cast<float>(depW), static_cast<float>(depH),
            1.0f, 1.0f, 0.0f, 0.0f, 0.0f,
            0.0f /* as the game has it: opt.depthInverted says which way */, 0.0f, 0.0f
        };
        OptiBindAndDispatch(list, g_opti_pipe.depthToWork.get(),
                            g_opti_frame.depth, depSrvFmt,
                            nullptr, DXGI_FORMAT_R8G8B8A8_UNORM,
                            depth_uav, DXGI_FORMAT_R32_FLOAT,
                            nullptr, DXGI_FORMAT_R16G16B16A16_FLOAT,
                            c, work_w, work_h);

        auto toSrv = Barrier(depth_uav, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        list->ResourceBarrier(1, &toSrv);

        if (needDepBarrier)
        {
            auto b = Barrier(g_opti_frame.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, g_opti_frame.depthState);
            list->ResourceBarrier(1, &b);
        }
    }

    return convertedMVs;
}

static void OptiNativeSeedHudMarks(ID3D12GraphicsCommandList *list, ID3D12Resource *after_full)
{
    if (!g_opti_frame.valid || list == nullptr || after_full == nullptr)
        return;

    ID3D12Resource* marksTex = g_msm.marks[g_msm.marks_now].get();
    if (marksTex == nullptr || g_msm.full_w == 0 || g_msm.full_h == 0)
        return;

    ID3D12Resource* srcTex = nullptr;
    D3D12_RESOURCE_STATES srcState = D3D12_RESOURCE_STATE_COMMON;
    float mode = 0.0f;

    if (g_opti_frame.hudless != nullptr)
    {
        srcTex = g_opti_frame.hudless;
        srcState = g_opti_frame.hudlessState;
        mode = 0.0f;
    }
    else if (g_opti_frame.ui != nullptr)
    {
        srcTex = g_opti_frame.ui;
        srcState = g_opti_frame.uiState;
        mode = 1.0f;
    }
    else
    {
        return;
    }

    if (!OptiNativePipeReady())
        return;

    const auto afterDesc = after_full->GetDesc();
    const auto srcDesc = srcTex->GetDesc();
    const DXGI_FORMAT afterFmt = OptiResolveSrvFormat(afterDesc.Format, false);
    const DXGI_FORMAT srcFmt = OptiResolveSrvFormat(srcDesc.Format, false);

    auto afterToSrv = Barrier(after_full, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    auto marksToUav = Barrier(marksTex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->ResourceBarrier(1, &afterToSrv);
    list->ResourceBarrier(1, &marksToUav);

    const bool needSrcBarrier = (srcState & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) == 0;
    if (needSrcBarrier)
    {
        auto b = Barrier(srcTex, srcState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        list->ResourceBarrier(1, &b);
    }

    const float c[12] = {
        static_cast<float>(g_msm.full_w), static_cast<float>(g_msm.full_h),
        static_cast<float>(srcDesc.Width), static_cast<float>(srcDesc.Height),
        1.0f, 1.0f, 0.0f, 0.0f, mode, 0.0f, 0.0f, 0.0f
    };
    OptiBindAndDispatch(list, g_opti_pipe.hudMarks.get(),
                        after_full, afterFmt,
                        srcTex, srcFmt,
                        marksTex, DXGI_FORMAT_R8_UINT,
                        nullptr, DXGI_FORMAT_R16G16B16A16_FLOAT,
                        c, g_msm.full_w, g_msm.full_h);

    if (needSrcBarrier)
    {
        auto b = Barrier(srcTex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, srcState);
        list->ResourceBarrier(1, &b);
    }

    auto marksToSrv = Barrier(marksTex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    auto afterToCopy = Barrier(after_full, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->ResourceBarrier(1, &marksToSrv);
    list->ResourceBarrier(1, &afterToCopy);
    g_msm.marks_hold = 2;
}

// The pair's HUD map (FgSlot::hud, read by the presenter: sm_hud.h Show / Draw) made from what the game itself says is
// its HUD - its HUDless picture, else its UI picture - instead of the SMHUD network's guess. Every frame in between,
// whichever generator made it, then shows the HUD as the real frame has it: not moved with the world, not smeared.
// after_full: the real frame at the picture's size (COPY_SOURCE at rest). False: nothing from the game for this frame.
static bool OptiNativeHudMap(ID3D12GraphicsCommandList *list, ID3D12Resource *after_full, winrt::com_ptr<ID3D12Resource> &map)
{
    if (!g_opti_frame.valid || list == nullptr || after_full == nullptr)
        return false;

    ID3D12Resource *src = g_opti_frame.hudless != nullptr ? g_opti_frame.hudless : g_opti_frame.ui;
    if (src == nullptr)
        return false;
    const bool uiMode = g_opti_frame.hudless == nullptr;
    const D3D12_RESOURCE_STATES srcState = uiMode ? g_opti_frame.uiState : g_opti_frame.hudlessState;
    const UINT srcW = uiMode ? g_opti_frame.uiWidth : g_opti_frame.hudlessWidth;
    const UINT srcH = uiMode ? g_opti_frame.uiHeight : g_opti_frame.hudlessHeight;

    const auto afterDesc = after_full->GetDesc();
    UINT mw = 0, mh = 0;
    float perX = 0.0f, perY = 0.0f;
    if (!smhud::NativeSizes(static_cast<UINT>(afterDesc.Width), afterDesc.Height, afterDesc.Format, mw, mh, perX, perY) ||
        !OptiNativePipeReady())
        return false;

    const UINT64 bytes = (UINT64(mw) * mh * 2 + 255) & ~255ull;
    if (!map || map->GetDesc().Width < bytes || (map->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0)
    {
        map = nullptr;
        D3D12_HEAP_PROPERTIES heap = {};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc = {};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = bytes;
        desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(lfCore.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
                                                          nullptr, IID_PPV_ARGS(map.put()))))
        {
            map = nullptr;
            return false;
        }
    }

    // The views: the real frame, the game's picture, (nothing), the map as a buffer of half floats.
    const UINT step = lfCore.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT baseIdx = (g_opti_pipe.slot % kOptiTables) * 4;
    g_opti_pipe.slot = (g_opti_pipe.slot + 1) % kOptiTables;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = g_opti_pipe.heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = g_opti_pipe.heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(baseIdx) * step;
    gpu.ptr += static_cast<UINT64>(baseIdx) * step;

    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    D3D12_CPU_DESCRIPTOR_HANDLE at = cpu;
    sd.Format = OptiResolveSrvFormat(afterDesc.Format, false);
    lfCore.device->CreateShaderResourceView(after_full, &sd, at);
    at.ptr += step;
    sd.Format = OptiResolveSrvFormat(src->GetDesc().Format, false);
    lfCore.device->CreateShaderResourceView(src, &sd, at);
    at.ptr += step;
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    ud.Format = DXGI_FORMAT_R16_FLOAT;
    ud.Buffer.NumElements = mw * mh;
    lfCore.device->CreateUnorderedAccessView(map.get(), nullptr, &ud, at);
    at.ptr += step;
    D3D12_UNORDERED_ACCESS_VIEW_DESC none = {};
    none.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    none.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    lfCore.device->CreateUnorderedAccessView(nullptr, nullptr, &none, at);

    const bool needSrcBarrier = (srcState & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) == 0;
    D3D12_RESOURCE_BARRIER in[3] = {
        Barrier(after_full, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
        Barrier(map.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
        Barrier(src, srcState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)};
    list->ResourceBarrier(needSrcBarrier ? 3 : 2, in);

    const float c[12] = {
        static_cast<float>(mw), static_cast<float>(mh),
        static_cast<float>(afterDesc.Width), static_cast<float>(afterDesc.Height),
        1.0f / perX, 1.0f / perY,
        static_cast<float>(srcW > 0 ? srcW : static_cast<UINT>(src->GetDesc().Width)),
        static_cast<float>(srcH > 0 ? srcH : src->GetDesc().Height),
        uiMode ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f};
    ID3D12DescriptorHeap *heaps[] = {g_opti_pipe.heap.get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(g_opti_pipe.root.get());
    list->SetPipelineState(g_opti_pipe.hudMap.get());
    list->SetComputeRoot32BitConstants(0, 12, c, 0);
    list->SetComputeRootDescriptorTable(1, gpu);
    list->Dispatch((mw + 7) / 8, (mh + 7) / 8, 1);

    D3D12_RESOURCE_BARRIER out[3] = {
        Barrier(after_full, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE),
        Barrier(map.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
        Barrier(src, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, srcState)};
    list->ResourceBarrier(needSrcBarrier ? 3 : 2, out);
    return true;
}

// This real frame without its HUD (FgReal::clean, COPY_SOURCE at rest), from the game's HUDless picture - the pair our
// own generator makes its frames in between from (lf_dlssg.inl). after_full: the real frame (its size and format).
// False: no HUDless picture from the game for this frame.
static bool OptiNativeClean(ID3D12GraphicsCommandList *list, ID3D12Resource *after_full, winrt::com_ptr<ID3D12Resource> &clean)
{
    if (!g_opti_frame.valid || g_opti_frame.hudless == nullptr || list == nullptr || after_full == nullptr ||
        !OptiNativePipeReady())
        return false;

    const auto fd = after_full->GetDesc();
    bool fresh = false;
    if (!clean || clean->GetDesc().Width != fd.Width || clean->GetDesc().Height != fd.Height || clean->GetDesc().Format != fd.Format)
    {
        clean = nullptr;
        clean.attach(NewTexture(static_cast<UINT>(fd.Width), fd.Height, fd.Format, true));
        if (!clean)
            return false;
        fresh = true;
    }

    ID3D12Resource *src = g_opti_frame.hudless;
    const D3D12_RESOURCE_STATES srcState = g_opti_frame.hudlessState;
    const auto sd = src->GetDesc();
    const UINT srcW = g_opti_frame.hudlessWidth > 0 ? g_opti_frame.hudlessWidth : static_cast<UINT>(sd.Width);
    const UINT srcH = g_opti_frame.hudlessHeight > 0 ? g_opti_frame.hudlessHeight : sd.Height;
    const bool needSrcBarrier = (srcState & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) == 0;

    D3D12_RESOURCE_BARRIER in[2] = {
        Barrier(clean.get(), fresh ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_COPY_SOURCE,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
        Barrier(src, srcState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)};
    list->ResourceBarrier(needSrcBarrier ? 2 : 1, in);

    const float c[12] = {
        static_cast<float>(fd.Width), static_cast<float>(fd.Height), static_cast<float>(fd.Width), static_cast<float>(fd.Height),
        1.0f, 1.0f, static_cast<float>(srcW), static_cast<float>(srcH), 0.0f, 0.0f, 0.0f, 0.0f};
    OptiBindAndDispatch(list, g_opti_pipe.toClean.get(), after_full, OptiResolveSrvFormat(fd.Format, false), src,
                        OptiResolveSrvFormat(sd.Format, false), clean.get(), OptiResolveSrvFormat(fd.Format, false), nullptr,
                        DXGI_FORMAT_R16G16B16A16_FLOAT, c, static_cast<UINT>(fd.Width), fd.Height);

    D3D12_RESOURCE_BARRIER out[2] = {
        Barrier(clean.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
        Barrier(src, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, srcState)};
    list->ResourceBarrier(needSrcBarrier ? 2 : 1, out);
    return true;
}

static bool OptiGameReady(UINT w, UINT h)
{
    OptiGamePipe &g = g_game;
    if (g.failed || lfCore.device == nullptr)
        return false;

    if (!g.ready)
    {
        // (r106: and t5 / t6 at 8 - the real frames as shown, for CSGameDraw; the other passes leave them unread.)
        D3D12_DESCRIPTOR_RANGE ranges[3] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 0, 0, 0},
                                            {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 0, 0, 5},
                                            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 6, 5, 0, 8}};
        D3D12_ROOT_PARAMETER params[2] = {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.Num32BitValues = 16;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 3;
        params[1].DescriptorTable.pDescriptorRanges = ranges;
        D3D12_STATIC_SAMPLER_DESC sampler = {};
        sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxAnisotropy = 1;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        D3D12_ROOT_SIGNATURE_DESC rdesc = {2, params, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        winrt::com_ptr<ID3DBlob> sig, err;
        if (FAILED(D3D12SerializeRootSignature(&rdesc, D3D_ROOT_SIGNATURE_VERSION_1, sig.put(), err.put())) ||
            FAILED(lfCore.device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(g.root.put()))))
        {
            g.failed = true;
            Trace("[game] the game-motion generator is not available (root signature)");
            return false;
        }
        auto build = [&](const char *entry, winrt::com_ptr<ID3D12PipelineState> &out) -> bool {
            winrt::com_ptr<ID3DBlob> code, cErr;
            if (FAILED(CachedCompile(kGameWarpHlsl, sizeof(kGameWarpHlsl) - 1, "nodix-game-warp.hlsl", nullptr, nullptr, entry, "cs_5_0",
                                     D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, code.put(), cErr.put())))
                return false;
            D3D12_COMPUTE_PIPELINE_STATE_DESC pso = {};
            pso.pRootSignature = g.root.get();
            pso.CS = {code->GetBufferPointer(), code->GetBufferSize()};
            return SUCCEEDED(lfCore.device->CreateComputePipelineState(&pso, IID_PPV_ARGS(out.put())));
        };
        D3D12_DESCRIPTOR_HEAP_DESC hdesc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kOptiTables * 16, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        if (!build("CSGameClear", g.clear) || !build("CSGameScatterNear", g.scatterNear) || !build("CSGameScatterMove", g.scatterMove) ||
            !build("CSGameDraw", g.draw) || !build("CSMvClear", g.mvClear) || !build("CSMvCheck", g.mvCheck) ||
            !build("CSGameVerify", g.verify) || !build("CSUiComposite", g.uiComposite) || !build("CSHudMask", g.hudMask) || !build("CSFlow", g.flowPso) || !build("CSCutClear", g.cutClear) || !build("CSCutScore", g.cutScore) ||
            FAILED(lfCore.device->CreateDescriptorHeap(&hdesc, IID_PPV_ARGS(g.heap.put()))))
        {
            g.failed = true;
            Trace("[game] the game-motion generator is not available (its passes)");
            return false;
        }
        {
            D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
            D3D12_RESOURCE_DESC bd = {};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = 256; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            // (r117: the cut count; zero until the first pair counts it - no cut.)
            if (FAILED(lfCore.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                              nullptr, IID_PPV_ARGS(g.cut.put()))))
            {
                g.failed = true;
                Trace("[game] the game-motion generator is not available (its cut count)");
                return false;
            }
        }
        g.ready = true;
        Trace("[game] SMFG makes its frames in between from the game's own motion vectors and depth, pixel by pixel");
    }

    if (g.w != w || g.h != h || !g.landKey || !g.landMove || !g.mask || !g.flow)
    {
        g.landKey = nullptr;
        g.landMove = nullptr;
        g.mask = nullptr;
        g.maskValid = false;
        g.flow = nullptr;
        g.flowValid = false;
        D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC d = {};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w; d.Height = h; d.DepthOrArraySize = 1; d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        d.Format = DXGI_FORMAT_R32_UINT;
        if (FAILED(lfCore.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                          IID_PPV_ARGS(g.landKey.put()))))
            return false;
        d.Format = DXGI_FORMAT_R16G16_FLOAT;
        if (FAILED(lfCore.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                          IID_PPV_ARGS(g.landMove.put()))))
        {
            g.landKey = nullptr;
            return false;
        }
        d.Format = DXGI_FORMAT_R16_FLOAT;
        if (FAILED(lfCore.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                          nullptr, IID_PPV_ARGS(g.mask.put()))))
        {
            g.landKey = nullptr;
            g.landMove = nullptr;
            return false;
        }
        d.Format = DXGI_FORMAT_R16G16_FLOAT;
        d.Width = (w + 3) / 4;
        d.Height = (h + 3) / 4;
        if (FAILED(lfCore.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                          nullptr, IID_PPV_ARGS(g.flow.put()))))
        {
            g.landKey = nullptr;
            g.landMove = nullptr;
            g.mask = nullptr;
            return false;
        }
        g.w = w; g.h = h;
    }
    return true;
}

// Whether this pair can go the game-motion way: the game's vectors are here (depth helps; it goes without).
static bool OptiGameAvailable() { return g_opti_frame.valid && g_opti_frame.velocity != nullptr && !g_game.failed; }

// One frame in between at `moment` (0 the frame before .. 1 the frame after) into `into` (into_rest at rest), from
// `before` / `after` (rest at rest: COPY_SOURCE) and the game's motion vectors and depth of the frame after.
static bool OptiGameFrame(ID3D12GraphicsCommandList *list, ID3D12Resource *before, ID3D12Resource *after, D3D12_RESOURCE_STATES rest,
                          ID3D12Resource *into, D3D12_RESOURCE_STATES into_rest, float moment, ID3D12Resource *shownBefore,
                          ID3D12Resource *shownAfter)
{
    // (r106: before / after the game's HUDless pictures, shownBefore / shownAfter the real frames - or both null.)
    const bool shown = shownBefore != nullptr && shownAfter != nullptr && shownBefore != before && shownAfter != after && g_game.maskValid;
    if (!OptiGameAvailable() || list == nullptr || before == nullptr || after == nullptr || into == nullptr)
        return false;
    const auto od = into->GetDesc();
    const UINT w = static_cast<UINT>(od.Width), h = od.Height;
    if (!OptiGameReady(w, h))
        return false;
    OptiGamePipe &g = g_game;

    ID3D12Resource *vel = g_opti_frame.velocity;
    ID3D12Resource *dep = g_opti_frame.depth;
    const auto vd = vel->GetDesc();
    const UINT mvW = g_opti_frame.velocityWidth > 0 ? g_opti_frame.velocityWidth : static_cast<UINT>(vd.Width);
    const UINT mvH = g_opti_frame.velocityHeight > 0 ? g_opti_frame.velocityHeight : vd.Height;
    UINT depW = 1, depH = 1;
    if (dep)
    {
        const auto dd = dep->GetDesc();
        depW = g_opti_frame.depthWidth > 0 ? g_opti_frame.depthWidth : static_cast<UINT>(dd.Width);
        depH = g_opti_frame.depthHeight > 0 ? g_opti_frame.depthHeight : dd.Height;
    }

    // The table: before, after, vectors, depth; near, move, into.
    const UINT step = lfCore.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT base = (g.slot % kOptiTables) * 16;
    g.slot = (g.slot + 1) % kOptiTables;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = g.heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = g.heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(base) * step;
    gpu.ptr += static_cast<UINT64>(base) * step;
    auto srv = [&](ID3D12Resource *res, bool depth) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        sd.Format = res ? OptiResolveSrvFormat(res->GetDesc().Format, depth) : DXGI_FORMAT_R32_FLOAT;
        lfCore.device->CreateShaderResourceView(res, &sd, cpu);
        cpu.ptr += step;
    };
    auto uav = [&](ID3D12Resource *res, DXGI_FORMAT fmt) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
        ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        ud.Format = fmt;
        lfCore.device->CreateUnorderedAccessView(res, nullptr, &ud, cpu);
        cpu.ptr += step;
    };
    ID3D12Resource *depBefore = (dep && g_opti_frame.depthBefore && g_opti_frame.depthBefore->GetDesc().Width == dep->GetDesc().Width &&
                                 g_opti_frame.depthBefore->GetDesc().Height == dep->GetDesc().Height) ? g_opti_frame.depthBefore : nullptr;
    srv(before, false);
    srv(after, false);
    srv(vel, false);
    srv(dep, true);
    srv(depBefore, true);
    uav(g.landKey.get(), DXGI_FORMAT_R32_UINT);
    uav(g.landMove.get(), DXGI_FORMAT_R16G16_FLOAT);
    uav(into, OptiResolveSrvFormat(od.Format, false));
    srv(shown ? shownBefore : before, false);
    srv(shown ? shownAfter : after, false);
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC md = {};
        md.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        md.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        md.Texture2D.MipLevels = 1;
        md.Format = DXGI_FORMAT_R16_FLOAT;
        lfCore.device->CreateShaderResourceView(g.mask.get(), &md, cpu);
        cpu.ptr += step;
    }
    ID3D12Resource *velBefore = g_opti_frame.velocityBefore;
    if (velBefore && (velBefore->GetDesc().Width != vel->GetDesc().Width || velBefore->GetDesc().Height != vel->GetDesc().Height ||
                      g_opti_frame.reset))
        velBefore = nullptr;
    srv(velBefore ? velBefore : vel, false);
    srv(g.flow.get(), false);
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC bd = {};
        bd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        bd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        bd.Format = DXGI_FORMAT_R32_UINT;
        bd.Buffer.NumElements = 4;
        lfCore.device->CreateShaderResourceView(g.cut.get(), &bd, cpu);
        cpu.ptr += step;
    }

    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const bool velBarrier = (g_opti_frame.velocityState & read) == 0;
    const bool depBarrier = dep != nullptr && (g_opti_frame.depthState & read) == 0;
    std::vector<D3D12_RESOURCE_BARRIER> open = {Barrier(before, rest, read), Barrier(after, rest, read),
                                                Barrier(into, into_rest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
    if (shown) { open.push_back(Barrier(shownBefore, rest, read)); open.push_back(Barrier(shownAfter, rest, read)); }
    if (velBarrier) open.push_back(Barrier(vel, g_opti_frame.velocityState, read));
    if (depBarrier) open.push_back(Barrier(dep, g_opti_frame.depthState, read));
    list->ResourceBarrier(static_cast<UINT>(open.size()), open.data());

    const float c[16] = {static_cast<float>(w), static_cast<float>(h), static_cast<float>(mvW), static_cast<float>(mvH),
                         g_opti_frame.mvScaleX, g_opti_frame.mvScaleY, moment, g_opti_frame.isInvertedDepth ? 1.0f : 0.0f,
                         static_cast<float>(depW), static_cast<float>(depH), dep ? 1.0f : 0.0f, depBefore ? 1.0f : 0.0f,
                         shown ? 1.0f : 0.0f, velBefore ? 1.0f : 0.0f, 0.0f, g.flowValid ? 1.0f : 0.0f};
    ID3D12DescriptorHeap *heaps[] = {g.heap.get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(g.root.get());
    list->SetComputeRoot32BitConstants(0, 16, c, 0);
    list->SetComputeRootDescriptorTable(1, gpu);
    D3D12_RESOURCE_BARRIER between[2] = {};
    between[0].Type = between[1].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    between[0].UAV.pResource = g.landKey.get();
    between[1].UAV.pResource = g.landMove.get();

    list->SetPipelineState(g.clear.get());
    list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    list->ResourceBarrier(2, between);
    list->SetPipelineState(g.scatterNear.get());
    list->Dispatch((mvW + 7) / 8, (mvH + 7) / 8, 1);
    list->ResourceBarrier(2, between);
    list->SetPipelineState(g.scatterMove.get());
    list->Dispatch((mvW + 7) / 8, (mvH + 7) / 8, 1);
    list->ResourceBarrier(2, between);
    list->SetPipelineState(g.draw.get());
    list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);

    std::vector<D3D12_RESOURCE_BARRIER> shut = {Barrier(before, read, rest), Barrier(after, read, rest),
                                                Barrier(into, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, into_rest)};
    if (shown) { shut.push_back(Barrier(shownBefore, read, rest)); shut.push_back(Barrier(shownAfter, read, rest)); }
    if (velBarrier) shut.push_back(Barrier(vel, read, g_opti_frame.velocityState));
    if (depBarrier) shut.push_back(Barrier(dep, read, g_opti_frame.depthState));
    list->ResourceBarrier(static_cast<UINT>(shut.size()), shut.data());
    return true;
}


// ---- r122, SMFG Raster (experimental, Config SM_Raster): a frame in between drawn by the card's rasteriser. A mesh, a
// corner every few motion texels (SM_RASTER_STEP, 4), is moved by the game's own vectors to the moment and drawn with the
// frame as its texture; the hardware's depth test (the game's depth) decides what is in front. The frame after is drawn
// carried back, the frame before carried on by its own vectors (a steady motion); a triangle torn open on the way
// (something came out from behind something) says so and goes behind everything whole. Then together (CSRasterMerge):
// the frame after where it is whole, the frame before where that is torn, the less torn where both are. Proved on the
// owner's captures with tools\capture\smfg_offline SMFG_RASTER (raster.hlsl) - the plate under a car no longer twice.
static const char kRasterHlsl[] = R"hlsl(
cbuffer K : register(b0)
{
    float outW; float outH; float mvW; float mvH;
    float scaleX; float scaleY; float moment; float inverted;
    float depW; float depH; float side; float stepT;
    float pad0; float pad1; float pad2; float pad3;
};
Texture2D<float4> Pic : register(t0);       // draw: the frame drawn | merge: the frame before
Texture2D<float4> Vel : register(t1);       // draw: its vectors     | merge: the frame after
Texture2D<float4> Dep : register(t2);       // draw: its depth
Texture2D<float4> ColA : register(t3);
Texture2D<float2> InfA : register(t4);
Texture2D<float4> ColB : register(t5);
Texture2D<float2> InfB : register(t6);
Texture2D<float4> OtherVel : register(t7);  // draw: the other real frame's vectors
Buffer<uint> Cut : register(t8);            // the pair's cut count (CSCutScore)
RWTexture2D<float4> Out : register(u0);
SamplerState Lin : register(s0);

struct V2P { float4 pos : SV_Position; float2 src : TEXCOORD0; float near : TEXCOORD1; };

float Closeness(float2 uv)
{
    const int2 at = int2(min(saturate(uv) * float2(depW, depH), float2(depW, depH) - 1.0f));
    const float d = saturate(Dep.Load(int3(at, 0)).x);
    return inverted > 0.5f ? d : 1.0f - d;
}

V2P VSMesh(uint id : SV_VertexID)
{
    const uint st = (uint)stepT;
    const uint cellsX = ((uint)mvW - 1u + st - 1u) / st;
    const uint cell = id / 6u, corner = id % 6u;
    const uint2 c = uint2(cell % cellsX, cell / cellsX);
    const uint2 offs[6] = { uint2(0, 0), uint2(1, 0), uint2(0, 1), uint2(1, 0), uint2(1, 1), uint2(0, 1) };
    const uint2 t = min((c + offs[corner]) * st, uint2((uint)mvW - 1u, (uint)mvH - 1u));
    const float2 per = float2(outW / mvW, outH / mvH);
    const float2 srcPx = (float2(t) + 0.5f) * per;
    const float2 went = -Vel.Load(int3(t, 0)).xy * float2(scaleX, scaleY) * per;
    const float2 at = side < 0.5f ? srcPx - (1.0f - moment) * went : srcPx + moment * went;
    V2P o;
    o.near = Closeness((float2(t) + 0.5f) / float2(mvW, mvH));
    {
        // a corner the other frame does not show going this way comes out from behind something: behind everything
        const float2 there = side < 0.5f ? srcPx - went : srcPx + went;
        float2 thereWent = went;
        if (all(there >= 0.0f) && all(there < float2(outW, outH)))
            thereWent = -OtherVel.Load(int3(int2(min(there / per, float2(mvW, mvH) - 1.0f)), 0)).xy * float2(scaleX, scaleY) * per;
        if (length(thereWent - went) > max(4.0f, 0.25f * length(went))) o.near = 0.0f;
    }
    o.pos = float4(at.x / outW * 2.0f - 1.0f, 1.0f - at.y / outH * 2.0f, 0.98f * (1.0f - o.near), 1.0f);
    o.src = srcPx;
    return o;
}

struct PSOut { float4 color : SV_Target0; float2 info : SV_Target1; float depth : SV_Depth; };

PSOut PSMesh(V2P i)
{
    PSOut o;
    o.color = float4(Pic.SampleLevel(Lin, i.src / float2(outW, outH), 0).rgb, 1.0f);
    const float2 dx = ddx(i.src), dy = ddy(i.src);
    const float area = abs(dx.x * dy.y - dx.y * dy.x);
    o.info = float2(area, i.near);
    o.depth = area < 0.25f ? 0.99f + 0.009f * saturate(area * 4.0f) : i.pos.z;
    return o;
}

float Whole(float area) { return saturate((area - 0.15f) / 0.25f); }

[numthreads(8, 8, 1)]
void CSRasterMerge(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)outW || id.y >= (uint)outH) return;
    const int3 at = int3(id.xy, 0);
    if (Cut[0] > 4608u) { Out[id.xy] = float4(moment < 0.5f ? Pic.Load(at).rgb : Vel.Load(at).rgb, 1.0f); return; }
    const float4 a = ColA.Load(at), b = ColB.Load(at);
    const float2 ia = InfA.Load(at), ib = InfB.Load(at);
    const float wa = a.a > 0.5f ? Whole(ia.x) : 0.0f;
    const float wb = b.a > 0.5f ? Whole(ib.x) : 0.0f;
    float3 made;
    if (wa > 0.0f || wb > 0.0f)
    {
        const float kb = wb, ka = wa * (1.0f - wb);
        made = (a.rgb * ka + b.rgb * kb) / max(ka + kb, 1e-5f);
    }
    else if (a.a > 0.5f || b.a > 0.5f)
    {
        const bool useA = a.a > 0.5f && (b.a < 0.5f || ia.x > ib.x * 1.2f || (abs(ia.x - ib.x) <= ib.x * 0.2f && ia.y < ib.y));
        made = useA ? a.rgb : b.rgb;
    }
    else made = moment < 0.5f ? Pic.Load(at).rgb : Vel.Load(at).rgb;   // nothing drew here: the nearer real frame
    Out[id.xy] = float4(made, 1.0f);
}
)hlsl";

static struct OptiRasterPipe
{
    winrt::com_ptr<ID3D12RootSignature> root;
    winrt::com_ptr<ID3D12PipelineState> draw, merge;
    winrt::com_ptr<ID3D12DescriptorHeap> heap, rtv, dsv;
    winrt::com_ptr<ID3D12Resource> col[2], inf[2], depth;
    UINT w = 0, h = 0, slot = 0, step = 4;
    bool ready = false, failed = false;
} g_raster;

static bool OptiRasterReady(UINT w, UINT h)
{
    OptiRasterPipe &r = g_raster;
    if (r.failed || lfCore.device == nullptr) return false;
    if (!r.ready)
    {
        D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 9, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 9}};
        D3D12_ROOT_PARAMETER params[2] = {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.Num32BitValues = 16;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 2;
        params[1].DescriptorTable.pDescriptorRanges = ranges;
        D3D12_STATIC_SAMPLER_DESC sampler = {};
        sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        D3D12_ROOT_SIGNATURE_DESC rdesc = {2, params, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        winrt::com_ptr<ID3DBlob> sig, err, vs, ps, cs;
        auto build = [&](const char *entry, const char *target, winrt::com_ptr<ID3DBlob> &out) {
            winrt::com_ptr<ID3DBlob> e;
            return SUCCEEDED(CachedCompile(kRasterHlsl, sizeof(kRasterHlsl) - 1, "nodix-raster.hlsl", nullptr, nullptr, entry, target,
                                           D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, out.put(), e.put()));
        };
        if (FAILED(D3D12SerializeRootSignature(&rdesc, D3D_ROOT_SIGNATURE_VERSION_1, sig.put(), err.put())) ||
            FAILED(lfCore.device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(r.root.put()))) ||
            !build("VSMesh", "vs_5_0", vs) || !build("PSMesh", "ps_5_0", ps) || !build("CSRasterMerge", "cs_5_0", cs))
        {
            r.failed = true;
            Trace("[raster] SMFG Raster is not available here (its shaders) - SMFG makes the frames");
            return false;
        }
        D3D12_GRAPHICS_PIPELINE_STATE_DESC g = {};
        g.pRootSignature = r.root.get();
        g.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        g.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        for (auto &t : g.BlendState.RenderTarget) t.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        g.SampleMask = UINT_MAX;
        g.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        g.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        g.RasterizerState.DepthClipEnable = TRUE;
        g.DepthStencilState.DepthEnable = TRUE;
        g.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        g.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
        g.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        g.NumRenderTargets = 2;
        g.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
        g.RTVFormats[1] = DXGI_FORMAT_R16G16_FLOAT;
        g.DSVFormat = DXGI_FORMAT_D32_FLOAT;
        g.SampleDesc.Count = 1;
        D3D12_COMPUTE_PIPELINE_STATE_DESC c = {};
        c.pRootSignature = r.root.get();
        c.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
        D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kOptiTables * 10, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        D3D12_DESCRIPTOR_HEAP_DESC rd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        D3D12_DESCRIPTOR_HEAP_DESC dd = {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        if (FAILED(lfCore.device->CreateGraphicsPipelineState(&g, IID_PPV_ARGS(r.draw.put()))) ||
            FAILED(lfCore.device->CreateComputePipelineState(&c, IID_PPV_ARGS(r.merge.put()))) ||
            FAILED(lfCore.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(r.heap.put()))) ||
            FAILED(lfCore.device->CreateDescriptorHeap(&rd, IID_PPV_ARGS(r.rtv.put()))) ||
            FAILED(lfCore.device->CreateDescriptorHeap(&dd, IID_PPV_ARGS(r.dsv.put()))))
        {
            r.failed = true;
            Trace("[raster] SMFG Raster is not available here (its pipelines) - SMFG makes the frames");
            return false;
        }
        char v[8] = {};
        if (GetEnvironmentVariableA("SM_RASTER_STEP", v, sizeof(v)) > 0) r.step = static_cast<UINT>(std::clamp(atoi(v), 1, 16));
        r.ready = true;
        Trace("[raster] SMFG Raster: the frames in between drawn by the rasteriser, a mesh corner every %u motion texels", r.step);
    }
    if (r.w != w || r.h != h || !r.depth)
    {
        for (auto &t : r.col) t = nullptr;
        for (auto &t : r.inf) t = nullptr;
        r.depth = nullptr;
        D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC d = {};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w; d.Height = h; d.DepthOrArraySize = 1; d.MipLevels = 1; d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        const UINT inc = lfCore.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        D3D12_CPU_DESCRIPTOR_HANDLE rh = r.rtv->GetCPUDescriptorHandleForHeapStart();
        for (int k = 0; k < 2; ++k)
        {
            D3D12_CLEAR_VALUE cv = {};
            d.Format = cv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            if (FAILED(lfCore.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv,
                                                              IID_PPV_ARGS(r.col[k].put()))))
                return false;
            d.Format = cv.Format = DXGI_FORMAT_R16G16_FLOAT;
            if (FAILED(lfCore.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv,
                                                              IID_PPV_ARGS(r.inf[k].put()))))
                return false;
            lfCore.device->CreateRenderTargetView(r.col[k].get(), nullptr, rh); rh.ptr += inc;
            lfCore.device->CreateRenderTargetView(r.inf[k].get(), nullptr, rh); rh.ptr += inc;
        }
        D3D12_CLEAR_VALUE dv = {};
        dv.Format = d.Format = DXGI_FORMAT_D32_FLOAT;
        dv.DepthStencil.Depth = 1.0f;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
        if (FAILED(lfCore.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_DEPTH_WRITE, &dv,
                                                          IID_PPV_ARGS(r.depth.put()))))
            return false;
        lfCore.device->CreateDepthStencilView(r.depth.get(), nullptr, r.dsv->GetCPUDescriptorHandleForHeapStart());
        r.w = w; r.h = h;
    }
    return true;
}

static bool OptiRasterFrame(ID3D12GraphicsCommandList *list, ID3D12Resource *before, ID3D12Resource *after, D3D12_RESOURCE_STATES rest,
                            ID3D12Resource *into, D3D12_RESOURCE_STATES into_rest, float moment)
{
    if (!OptiGameAvailable() || list == nullptr || before == nullptr || after == nullptr || into == nullptr || g_opti_frame.depth == nullptr)
        return false;
    const auto od = into->GetDesc();
    const UINT w = static_cast<UINT>(od.Width), h = od.Height;
    if (!OptiGameReady(w, h) || !g_game.cut || !OptiRasterReady(w, h))
        return false;
    OptiRasterPipe &r = g_raster;
    ID3D12Resource *vel = g_opti_frame.velocity, *dep = g_opti_frame.depth;
    const auto vd = vel->GetDesc(), dd = dep->GetDesc();
    const UINT mvW = g_opti_frame.velocityWidth > 0 ? g_opti_frame.velocityWidth : static_cast<UINT>(vd.Width);
    const UINT mvH = g_opti_frame.velocityHeight > 0 ? g_opti_frame.velocityHeight : vd.Height;
    const UINT depW = g_opti_frame.depthWidth > 0 ? g_opti_frame.depthWidth : static_cast<UINT>(dd.Width);
    const UINT depH = g_opti_frame.depthHeight > 0 ? g_opti_frame.depthHeight : dd.Height;
    ID3D12Resource *velB = g_opti_frame.velocityBefore, *depB = g_opti_frame.depthBefore;
    const bool haveA = velB && depB && !g_opti_frame.reset && velB->GetDesc().Width == vd.Width && velB->GetDesc().Height == vd.Height &&
                       depB->GetDesc().Width == dd.Width && depB->GetDesc().Height == dd.Height;

    // every input readable by the vertex and the pixel shaders, for the draws and the merge
    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    struct In { ID3D12Resource *res; D3D12_RESOURCE_STATES state; };
    std::vector<In> ins = {{before, rest}, {after, rest}, {vel, g_opti_frame.velocityState}, {dep, g_opti_frame.depthState}};
    if (haveA)
    {
        ins.push_back({velB, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE});
        ins.push_back({depB, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE});
    }
    std::vector<D3D12_RESOURCE_BARRIER> open, shut;
    for (size_t i = 0; i < ins.size(); ++i)
    {
        bool seen = false;
        for (size_t j = 0; j < i; ++j) seen = seen || ins[j].res == ins[i].res;
        if (seen || ins[i].state == read) continue;
        open.push_back(Barrier(ins[i].res, ins[i].state, read));
        shut.push_back(Barrier(ins[i].res, read, ins[i].state));
    }
    if (!open.empty()) list->ResourceBarrier(static_cast<UINT>(open.size()), open.data());

    const UINT inc = lfCore.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto table = [&](ID3D12Resource *const t[9], ID3D12Resource *u) {
        const UINT base = (r.slot % kOptiTables) * 10;
        r.slot = (r.slot + 1) % kOptiTables;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = r.heap->GetCPUDescriptorHandleForHeapStart();
        D3D12_GPU_DESCRIPTOR_HANDLE gpu = r.heap->GetGPUDescriptorHandleForHeapStart();
        cpu.ptr += static_cast<SIZE_T>(base) * inc;
        gpu.ptr += static_cast<UINT64>(base) * inc;
        for (int k = 0; k < 9; ++k)
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
            sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            if (k == 8)
            {
                sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                sd.Format = DXGI_FORMAT_R32_UINT;
                sd.Buffer.NumElements = 4;
                lfCore.device->CreateShaderResourceView(g_game.cut.get(), &sd, cpu);
            }
            else
            {
                sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                sd.Texture2D.MipLevels = 1;
                sd.Format = t[k] ? OptiResolveSrvFormat(t[k]->GetDesc().Format, t[k] == dep || t[k] == depB) : DXGI_FORMAT_R16G16B16A16_FLOAT;
                lfCore.device->CreateShaderResourceView(t[k], &sd, cpu);
            }
            cpu.ptr += inc;
        }
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
        ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        ud.Format = u ? OptiResolveSrvFormat(u->GetDesc().Format, false) : DXGI_FORMAT_R16G16B16A16_FLOAT;
        lfCore.device->CreateUnorderedAccessView(u, nullptr, &ud, cpu);
        return gpu;
    };

    ID3D12DescriptorHeap *heaps[] = {r.heap.get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetGraphicsRootSignature(r.root.get());
    list->SetPipelineState(r.draw.get());
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const D3D12_VIEWPORT vp = {0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f};
    const D3D12_RECT sc = {0, 0, static_cast<LONG>(w), static_cast<LONG>(h)};
    list->RSSetViewports(1, &vp);
    list->RSSetScissorRects(1, &sc);
    const UINT rinc = lfCore.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    const D3D12_CPU_DESCRIPTOR_HANDLE dsv = r.dsv->GetCPUDescriptorHandleForHeapStart();
    const float zero[4] = {0, 0, 0, 0};
    const UINT cells = ((mvW - 1 + r.step - 1) / r.step) * ((mvH - 1 + r.step - 1) / r.step);
    for (int side = 0; side < 2; ++side)   // 0: the frame after carried back (col[0]), 1: the frame before carried on (col[1])
    {
        D3D12_CPU_DESCRIPTOR_HANDLE rt[2] = {r.rtv->GetCPUDescriptorHandleForHeapStart(), r.rtv->GetCPUDescriptorHandleForHeapStart()};
        rt[0].ptr += static_cast<SIZE_T>(side * 2) * rinc;
        rt[1].ptr += static_cast<SIZE_T>(side * 2 + 1) * rinc;
        list->ClearRenderTargetView(rt[0], zero, 0, nullptr);
        list->ClearRenderTargetView(rt[1], zero, 0, nullptr);
        if (side == 1 && !haveA) continue;
        list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
        list->OMSetRenderTargets(2, rt, FALSE, &dsv);
        ID3D12Resource *t[9] = {side ? before : after, side ? velB : vel, side ? depB : dep, nullptr, nullptr, nullptr, nullptr,
                                side ? vel : (haveA ? velB : vel), nullptr};
        const D3D12_GPU_DESCRIPTOR_HANDLE gpu = table(t, nullptr);
        const float c[16] = {static_cast<float>(w), static_cast<float>(h), static_cast<float>(mvW), static_cast<float>(mvH),
                             g_opti_frame.mvScaleX, g_opti_frame.mvScaleY, moment, g_opti_frame.isInvertedDepth ? 1.0f : 0.0f,
                             static_cast<float>(depW), static_cast<float>(depH), static_cast<float>(side), static_cast<float>(r.step),
                             0.0f, 0.0f, 0.0f, 0.0f};
        list->SetGraphicsRoot32BitConstants(0, 16, c, 0);
        list->SetGraphicsRootDescriptorTable(1, gpu);
        list->DrawInstanced(cells * 6, 1, 0, 0);
    }

    // together
    D3D12_RESOURCE_BARRIER toRead[5] = {Barrier(r.col[0].get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                                        Barrier(r.inf[0].get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                                        Barrier(r.col[1].get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                                        Barrier(r.inf[1].get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                                        Barrier(into, into_rest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
    list->ResourceBarrier(5, toRead);
    {
        ID3D12Resource *t[9] = {before, after, nullptr, r.col[1].get(), r.inf[1].get(), r.col[0].get(), r.inf[0].get(), nullptr, nullptr};
        const D3D12_GPU_DESCRIPTOR_HANDLE gpu = table(t, into);
        const float c[16] = {static_cast<float>(w), static_cast<float>(h), static_cast<float>(mvW), static_cast<float>(mvH),
                             g_opti_frame.mvScaleX, g_opti_frame.mvScaleY, moment, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
        list->SetComputeRootSignature(r.root.get());
        list->SetPipelineState(r.merge.get());
        list->SetComputeRoot32BitConstants(0, 16, c, 0);
        list->SetComputeRootDescriptorTable(1, gpu);
        list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    }
    D3D12_RESOURCE_BARRIER back[5] = {Barrier(r.col[0].get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
                                      Barrier(r.inf[0].get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
                                      Barrier(r.col[1].get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
                                      Barrier(r.inf[1].get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
                                      Barrier(into, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, into_rest)};
    list->ResourceBarrier(5, back);
    if (!shut.empty()) list->ResourceBarrier(static_cast<UINT>(shut.size()), shut.data());
    return true;
}

// r117: whether the pair is a cut (CSCutClear, CSCutScore) - once, before its frames in between, on the card only.
// before / after: the frames the frames in between are made of (COPY_SOURCE at rest).
static void OptiGameCutCheck(ID3D12GraphicsCommandList *list, ID3D12Resource *before, ID3D12Resource *after)
{
    OptiGamePipe &g = g_game;
    if (!OptiGameAvailable() || list == nullptr || !before || !after)
        return;
    const auto od = after->GetDesc();
    const UINT w = static_cast<UINT>(od.Width), h = od.Height;
    if (!OptiGameReady(w, h) || !g.cut)
        return;
    ID3D12Resource *vel = g_opti_frame.velocity;
    const auto vd = vel->GetDesc();
    const UINT mvW = g_opti_frame.velocityWidth > 0 ? g_opti_frame.velocityWidth : static_cast<UINT>(vd.Width);
    const UINT mvH = g_opti_frame.velocityHeight > 0 ? g_opti_frame.velocityHeight : vd.Height;
    const UINT step = lfCore.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT base = (g.slot % kOptiTables) * 16;
    g.slot = (g.slot + 1) % kOptiTables;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = g.heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = g.heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(base) * step;
    gpu.ptr += static_cast<UINT64>(base) * step;
    auto srv = [&](ID3D12Resource *res) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        sd.Format = OptiResolveSrvFormat(res->GetDesc().Format, false);
        lfCore.device->CreateShaderResourceView(res, &sd, cpu);
        cpu.ptr += step;
    };
    // t0 t1 the frames, t2 the vectors, t3 t4 (not read), u0 the count
    srv(before);
    srv(after);
    srv(vel);
    srv(after);
    srv(after);
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    ud.Format = DXGI_FORMAT_R32_UINT;
    ud.Buffer.NumElements = 4;
    lfCore.device->CreateUnorderedAccessView(g.cut.get(), nullptr, &ud, cpu);

    const D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_COPY_SOURCE, read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const bool velBarrier = (g_opti_frame.velocityState & read) == 0;
    std::vector<D3D12_RESOURCE_BARRIER> open = {Barrier(before, rest, read), Barrier(after, rest, read),
                                                Barrier(g.cut.get(), read, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
    if (velBarrier) open.push_back(Barrier(vel, g_opti_frame.velocityState, read));
    list->ResourceBarrier(static_cast<UINT>(open.size()), open.data());
    const float c[16] = {static_cast<float>(w), static_cast<float>(h), static_cast<float>(mvW), static_cast<float>(mvH),
                         g_opti_frame.mvScaleX, g_opti_frame.mvScaleY, 0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    ID3D12DescriptorHeap *heaps[] = {g.heap.get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(g.root.get());
    list->SetComputeRoot32BitConstants(0, 16, c, 0);
    list->SetComputeRootDescriptorTable(1, gpu);
    list->SetPipelineState(g.cutClear.get());
    list->Dispatch(1, 1, 1);
    D3D12_RESOURCE_BARRIER between = {};
    between.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    between.UAV.pResource = g.cut.get();
    list->ResourceBarrier(1, &between);
    list->SetPipelineState(g.cutScore.get());
    list->Dispatch(16, 9, 1);
    std::vector<D3D12_RESOURCE_BARRIER> shut = {Barrier(before, read, rest), Barrier(after, read, rest),
                                                Barrier(g.cut.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, read)};
    if (velBarrier) shut.push_back(Barrier(vel, read, g_opti_frame.velocityState));
    list->ResourceBarrier(static_cast<UINT>(shut.size()), shut.data());
}

// r111: the picture's own motion of a pair (CSFlow) - once, before its frames in between. before / after: the frames
// the frames in between are made of (COPY_SOURCE at rest).
static void OptiGameFlow(ID3D12GraphicsCommandList *list, ID3D12Resource *before, ID3D12Resource *after)
{
    OptiGamePipe &g = g_game;
    g.flowValid = false;
    // (r114: on - proven on the owner's capture of a car's shadow in the sun (09:39:24): one shadow, where it stands, in
    // every frame in between. SM_FLOW=0: off. Known: on a fast-turning car seen from close by (08:49:18) a plain dark
    // panel can take the near road's way - its badge a few px out for a frame.)
    static const bool off = [] { char v[4] = {}; return GetEnvironmentVariableA("SM_FLOW", v, sizeof(v)) > 0 && v[0] == '0'; }();
    if (off || !OptiGameAvailable() || list == nullptr || !before || !after)
        return;
    const auto od = after->GetDesc();
    const UINT w = static_cast<UINT>(od.Width), h = od.Height;
    if (!OptiGameReady(w, h) || !g.flow)
        return;
    ID3D12Resource *vel = g_opti_frame.velocity;
    const auto vd = vel->GetDesc();
    const UINT mvW = g_opti_frame.velocityWidth > 0 ? g_opti_frame.velocityWidth : static_cast<UINT>(vd.Width);
    const UINT mvH = g_opti_frame.velocityHeight > 0 ? g_opti_frame.velocityHeight : vd.Height;

    const UINT step = lfCore.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT base = (g.slot % kOptiTables) * 16;
    g.slot = (g.slot + 1) % kOptiTables;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = g.heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = g.heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(base) * step;
    gpu.ptr += static_cast<UINT64>(base) * step;
    auto view = [&](ID3D12Resource *res, DXGI_FORMAT fmt, bool unordered) {
        if (unordered)
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
            ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            ud.Format = fmt;
            lfCore.device->CreateUnorderedAccessView(res, nullptr, &ud, cpu);
        }
        else
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
            sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sd.Texture2D.MipLevels = 1;
            sd.Format = fmt;
            lfCore.device->CreateShaderResourceView(res, &sd, cpu);
        }
        cpu.ptr += step;
    };
    const DXGI_FORMAT cf = OptiResolveSrvFormat(after->GetDesc().Format, false);
    // t0 t1 the frames, t2 the vectors, t3 the depth, t4 (not read), u0 the motion, u1 u2 (not written), t5 .. t9 (not read)
    ID3D12Resource *dep = g_opti_frame.depth;
    UINT depW = 1, depH = 1;
    if (dep)
    {
        const auto dd = dep->GetDesc();
        depW = g_opti_frame.depthWidth > 0 ? g_opti_frame.depthWidth : static_cast<UINT>(dd.Width);
        depH = g_opti_frame.depthHeight > 0 ? g_opti_frame.depthHeight : dd.Height;
    }
    view(before, OptiResolveSrvFormat(before->GetDesc().Format, false), false);
    view(after, cf, false);
    view(vel, OptiResolveSrvFormat(vd.Format, false), false);
    if (dep) view(dep, OptiResolveSrvFormat(dep->GetDesc().Format, true), false);
    else view(after, cf, false);
    view(after, cf, false);
    view(g.flow.get(), DXGI_FORMAT_R16G16_FLOAT, true);
    view(g.landKey.get(), DXGI_FORMAT_R32_UINT, true);
    view(g.landMove.get(), DXGI_FORMAT_R16G16_FLOAT, true);
    for (int i = 0; i < 5; ++i) view(after, cf, false);

    const D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_COPY_SOURCE, read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const bool velBarrier = (g_opti_frame.velocityState & read) == 0;
    std::vector<D3D12_RESOURCE_BARRIER> open = {Barrier(before, rest, read), Barrier(after, rest, read),
                                                Barrier(g.flow.get(), read, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
    if (velBarrier) open.push_back(Barrier(vel, g_opti_frame.velocityState, read));
    const bool depBarrier = dep != nullptr && (g_opti_frame.depthState & read) == 0;
    if (depBarrier) open.push_back(Barrier(dep, g_opti_frame.depthState, read));
    list->ResourceBarrier(static_cast<UINT>(open.size()), open.data());
    const float c[16] = {static_cast<float>(w), static_cast<float>(h), static_cast<float>(mvW), static_cast<float>(mvH),
                         g_opti_frame.mvScaleX, g_opti_frame.mvScaleY, 0.0f, g_opti_frame.isInvertedDepth ? 1.0f : 0.0f,
                         static_cast<float>(depW), static_cast<float>(depH), dep ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    ID3D12DescriptorHeap *heaps[] = {g.heap.get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(g.root.get());
    list->SetComputeRoot32BitConstants(0, 16, c, 0);
    list->SetComputeRootDescriptorTable(1, gpu);
    list->SetPipelineState(g.flowPso.get());
    list->Dispatch(((w + 3) / 4 + 7) / 8, ((h + 3) / 4 + 7) / 8, 1);
    std::vector<D3D12_RESOURCE_BARRIER> shut = {Barrier(before, read, rest), Barrier(after, read, rest),
                                                Barrier(g.flow.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, read)};
    if (velBarrier) shut.push_back(Barrier(vel, read, g_opti_frame.velocityState));
    if (depBarrier) shut.push_back(Barrier(dep, read, g_opti_frame.depthState));
    list->ResourceBarrier(static_cast<UINT>(shut.size()), shut.data());
    g.flowValid = true;
}

// r107: the HUD mask of a pair (CSHudMask) - once, before its frames in between. cleanBefore / cleanAfter: the
// HUDless pictures, shownBefore / shownAfter: the real frames, all at the picture's size, COPY_SOURCE at rest.
static void OptiGameHudMask(ID3D12GraphicsCommandList *list, ID3D12Resource *cleanBefore, ID3D12Resource *cleanAfter,
                            ID3D12Resource *shownBefore, ID3D12Resource *shownAfter)
{
    OptiGamePipe &g = g_game;
    g.maskValid = false;
    if (!OptiGameAvailable() || list == nullptr || !cleanBefore || !cleanAfter || !shownBefore || !shownAfter)
        return;
    const auto od = shownAfter->GetDesc();
    const UINT w = static_cast<UINT>(od.Width), h = od.Height;
    if (!OptiGameReady(w, h) || !g.mask)
        return;

    const UINT step = lfCore.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT base = (g.slot % kOptiTables) * 16;
    g.slot = (g.slot + 1) % kOptiTables;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = g.heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = g.heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(base) * step;
    gpu.ptr += static_cast<UINT64>(base) * step;
    auto view = [&](ID3D12Resource *res, DXGI_FORMAT fmt, bool unordered) {
        if (unordered)
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
            ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            ud.Format = fmt;
            lfCore.device->CreateUnorderedAccessView(res, nullptr, &ud, cpu);
        }
        else
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
            sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sd.Texture2D.MipLevels = 1;
            sd.Format = fmt;
            lfCore.device->CreateShaderResourceView(res, &sd, cpu);
        }
        cpu.ptr += step;
    };
    // t0 t1 (HUDless), t2 t3 t4 (not read), u0 the mask, u1 u2 (not written), t5 t6 (shown), t7 (not read)
    view(cleanBefore, OptiResolveSrvFormat(cleanBefore->GetDesc().Format, false), false);
    view(cleanAfter, OptiResolveSrvFormat(cleanAfter->GetDesc().Format, false), false);
    view(cleanAfter, OptiResolveSrvFormat(cleanAfter->GetDesc().Format, false), false);
    view(cleanAfter, OptiResolveSrvFormat(cleanAfter->GetDesc().Format, false), false);
    view(cleanAfter, OptiResolveSrvFormat(cleanAfter->GetDesc().Format, false), false);
    view(g.mask.get(), DXGI_FORMAT_R16_FLOAT, true);
    view(g.landKey.get(), DXGI_FORMAT_R32_UINT, true);
    view(g.landMove.get(), DXGI_FORMAT_R16G16_FLOAT, true);
    view(shownBefore, OptiResolveSrvFormat(shownBefore->GetDesc().Format, false), false);
    view(shownAfter, OptiResolveSrvFormat(shownAfter->GetDesc().Format, false), false);
    view(cleanAfter, OptiResolveSrvFormat(cleanAfter->GetDesc().Format, false), false);

    const D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_COPY_SOURCE, read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    D3D12_RESOURCE_BARRIER open[5] = {Barrier(cleanBefore, rest, read), Barrier(cleanAfter, rest, read), Barrier(shownBefore, rest, read),
                                      Barrier(shownAfter, rest, read), Barrier(g.mask.get(), read, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
    list->ResourceBarrier(5, open);
    float c[16] = {static_cast<float>(w), static_cast<float>(h), 1.0f, 1.0f};
    ID3D12DescriptorHeap *heaps[] = {g.heap.get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(g.root.get());
    list->SetComputeRoot32BitConstants(0, 16, c, 0);
    list->SetComputeRootDescriptorTable(1, gpu);
    list->SetPipelineState(g.hudMask.get());
    list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    D3D12_RESOURCE_BARRIER shut[5] = {Barrier(cleanBefore, read, rest), Barrier(cleanAfter, read, rest), Barrier(shownBefore, read, rest),
                                      Barrier(shownAfter, read, rest), Barrier(g.mask.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, read)};
    list->ResourceBarrier(5, shut);
    g.maskValid = true;
}

// r108, the capture (engine folder\captures\<time>\): up to three real pairs of a session written to disk as they came
// - the frames as shown, their HUDless pictures, the game's vectors (as given and as verified), the depth of both -
// when the picture moves fast (40 px a pair and more, by the check), ten seconds apart at least. Read back two seconds
// later and written by a thread of its own. So that the generator can be run on the very frames of a game here, and
// its every step looked at, instead of told from a photo of the screen. SM_CAPTURE=0: never.
struct OptiCaptureItem
{
    std::string name;
    winrt::com_ptr<ID3D12Resource> back;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT foot = {};
    UINT rows = 0;
    UINT64 rowBytes = 0, total = 0;
    UINT width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};

static struct OptiCaptureState
{
    std::vector<OptiCaptureItem> items;
    std::string info;
    std::wstring folder;
    ULONGLONG due = 0, last = 0;
    int made = 0;
    bool pending = false;
    bool justTaken = false;   // this pair's real frames were taken: its frames in between follow (OptiGameCaptureMade)
    // r116: a key's capture is a run of pairs one after another (p1_, p2_ ...: each one's real frame after and its frames
    // in between) - what was on the screen over a tenth of a second, the flicker from one pair to the next with it.
    int seqLeft = 0, seqIndex = 0;
    std::string prefix;
} g_capture;

// r116: one picture (COPY_SOURCE at rest) into the capture under `name`.
static void OptiCaptureTakeOne(ID3D12GraphicsCommandList *list, const std::string &name, ID3D12Resource *res,
                               D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COPY_SOURCE)
{
    if (list == nullptr || res == nullptr) return;
    OptiCaptureItem it;
    it.name = name;
    const D3D12_RESOURCE_DESC d = res->GetDesc();
    UINT64 total = 0;
    lfCore.device->GetCopyableFootprints(&d, 0, 1, 0, &it.foot, &it.rows, &it.rowBytes, &total);
    it.total = total;
    D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = total; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(lfCore.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                      IID_PPV_ARGS(it.back.put()))))
        return;
    it.width = static_cast<UINT>(d.Width);
    it.height = d.Height;
    it.format = d.Format;
    D3D12_TEXTURE_COPY_LOCATION dst = {};
    dst.pResource = it.back.get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = it.foot;
    D3D12_TEXTURE_COPY_LOCATION src = {};
    src.pResource = res;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    const bool move = state != D3D12_RESOURCE_STATE_COPY_SOURCE;
    if (move) { const auto b = Barrier(res, state, D3D12_RESOURCE_STATE_COPY_SOURCE); list->ResourceBarrier(1, &b); }
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    if (move) { const auto b = Barrier(res, D3D12_RESOURCE_STATE_COPY_SOURCE, state); list->ResourceBarrier(1, &b); }
    g_capture.items.push_back(std::move(it));
}

static void OptiCaptureWrite()
{
    OptiCaptureState &c = g_capture;
    struct Blob { std::wstring path; std::vector<unsigned char> bytes; };
    auto blobs = std::make_shared<std::vector<Blob>>();
    for (auto &it : c.items)
    {
        unsigned char *data = nullptr;
        D3D12_RANGE range = {0, static_cast<SIZE_T>(it.total)};   // (r108b: was pitch x rows - past the end where a row is not aligned)
        if (FAILED(it.back->Map(0, &range, reinterpret_cast<void **>(&data))) || data == nullptr)
            continue;
        Blob b;
        std::wstring wname(it.name.begin(), it.name.end());
        b.path = c.folder + L"\\" + wname + L".raw";
        // "NDXC", width, height, DXGI format, bytes a row - then the rows, tight.
        const UINT head[5] = {0x4358444E, it.width, it.height, static_cast<UINT>(it.format), static_cast<UINT>(it.rowBytes)};
        b.bytes.resize(sizeof(head) + it.rowBytes * it.rows);
        memcpy(b.bytes.data(), head, sizeof(head));
        for (UINT y = 0; y < it.rows; ++y)
            memcpy(b.bytes.data() + sizeof(head) + it.rowBytes * y, data + it.foot.Offset + static_cast<UINT64>(it.foot.Footprint.RowPitch) * y, it.rowBytes);
        D3D12_RANGE none = {0, 0};
        it.back->Unmap(0, &none);
        blobs->push_back(std::move(b));
    }
    Blob info;
    info.path = c.folder + L"\\info.txt";
    info.bytes.assign(c.info.begin(), c.info.end());
    blobs->push_back(std::move(info));
    const std::wstring folder = c.folder;
    c.items.clear();
    c.pending = false;
    std::thread([blobs, folder] {
        for (auto &b : *blobs)
        {
            HANDLE f = CreateFileW(b.path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (f == INVALID_HANDLE_VALUE) continue;
            DWORD wrote = 0;
            WriteFile(f, b.bytes.data(), static_cast<DWORD>(b.bytes.size()), &wrote, nullptr);
            CloseHandle(f);
        }
        std::string where(folder.begin(), folder.end());
        Trace("[capture] a pair written to %s", where.c_str());
    }).detach();
}

static void OptiGameCapture(ID3D12GraphicsCommandList *list, ID3D12Resource *beforeFull, ID3D12Resource *afterFull,
                            ID3D12Resource *beforeClean, ID3D12Resource *afterClean, double pairPx, const float *moments, unsigned count)
{
    static const bool never = [] { char v[4] = {}; return GetEnvironmentVariableA("SM_CAPTURE", v, sizeof(v)) > 0 && v[0] == '0'; }();
    OptiCaptureState &c = g_capture;
    const ULONGLONG now = GetTickCount64();
    if (c.pending)
    {
        // (r116: the run's next pair - its real frame after; its frames in between follow, OptiGameCaptureMade. A run
        // that stops - the game paused - is written as far as it came.)
        if (c.seqLeft > 0)
        {
            if (now - c.last > 5000) { c.seqLeft = 0; c.due = now; return; }
            char pre[16] = {};
            snprintf(pre, sizeof(pre), "p%d_", c.seqIndex);
            c.prefix = pre;
            OptiCaptureTakeOne(list, c.prefix + "after_shown", afterFull);
            // (r117: and what the pair is made of - the frame before of each is the run's pair before, so the generator
            // can be run on every pair of the run elsewhere, as a film, tools\capture\smfg_offline SMFG_PAIR=<n>.)
            if (afterClean) OptiCaptureTakeOne(list, c.prefix + "after_hudless", afterClean);
            if (g_opti_frame.velocity) OptiCaptureTakeOne(list, c.prefix + "mv_used", g_opti_frame.velocity, g_opti_frame.velocityState);
            if (g_opti_frame.depth) OptiCaptureTakeOne(list, c.prefix + "depth_after", g_opti_frame.depth, g_opti_frame.depthState);
            c.justTaken = true;
            ++c.seqIndex;
            if (--c.seqLeft == 0) c.due = now + 2000;
            return;
        }
        if (now >= c.due) OptiCaptureWrite();
        return;
    }
    // r111: Scroll Lock (r112: F10, Pause) in the game takes the pair at once, moving or not (a shadow while walking, any moment the player
    // sees go wrong) - eight a session at most; by itself, three fast pairs as before.
    // (r112: or F10, or Pause - a laptop has no Scroll Lock; and said in engine.log whenever one is seen. r113: or the
    // mouse's middle button - pressing the wheel down - the one the owner reached for.)
    // (r121: F10 alone - the owner: one key for every game, and none that moves the game; the mouse's middle button
    // switched Cyberpunk's camera. Sixty a session: the training data, 25 - 40 runs a game.)
    constexpr int kMostRuns = 60;
    static bool keyWas = false;
    const bool keyNow = (GetAsyncKeyState(VK_F10) & 0x8000) != 0;
    const bool asked = keyNow && !keyWas;
    keyWas = keyNow;
    if (asked) Trace("[capture] F10 pressed (%d of %d taken%s)", c.made, kMostRuns, c.pending ? ", the run before still being written - press again in a few seconds" : "");
    if (never || list == nullptr || !g_opti_frame.valid || g_opti_frame.velocity == nullptr || afterFull == nullptr || beforeFull == nullptr)
        return;
    // (r113: by itself not a cut - a loading screen giving way to the game "moves" 37000 px, and was the first of the
    // three in every session.)
    // (r115: by itself no longer, unless SM_CAPTURE=auto - three pairs a session read back from the card and written
    // during play, 110 MB each, and the pacing held every frame later for seconds after each: 60 -> 118 ms (09:52).)
    static const bool autoOn = [] { char v[8] = {}; return GetEnvironmentVariableA("SM_CAPTURE", v, sizeof(v)) > 0 && v[0] == 'a'; }();
    if (asked ? c.made >= kMostRuns : (!autoOn || c.made >= 3 || pairPx < 40.0 || pairPx > 3000.0 || (c.last != 0 && now - c.last < 10000)))
        return;

    // (r121: into G:\NODIX OPTISCALER\colab work\captures where that folder is - the owner's training drive - else the
    // engine's own folder; each run named by the game and the time.)
    wchar_t base[MAX_PATH] = {};
    std::wstring root;
    {
        const DWORD at = GetFileAttributesW(L"G:\\NODIX OPTISCALER\\colab work");
        if (at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_DIRECTORY)) root = L"G:\\NODIX OPTISCALER\\colab work";
        else { EngineDataPath(base); root = base; }
    }
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring game = exe;
    game = game.substr(game.find_last_of(L"\\/") + 1);
    if (game.size() > 4) game = game.substr(0, game.size() - 4);
    SYSTEMTIME st = {};
    GetLocalTime(&st);
    wchar_t stamp[160] = {};
    swprintf_s(stamp, L"%s_%04u%02u%02u-%02u%02u%02u", game.c_str(), st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    c.folder = root + L"\\captures";
    CreateDirectoryW(c.folder.c_str(), nullptr);
    c.folder += std::wstring(L"\\") + stamp;
    if (!CreateDirectoryW(c.folder.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
        return;

    auto take = [&](const char *name, ID3D12Resource *res, D3D12_RESOURCE_STATES state) {
        if (res == nullptr) return;
        OptiCaptureItem it;
        it.name = name;
        const D3D12_RESOURCE_DESC d = res->GetDesc();
        if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return;
        UINT64 total = 0;
        lfCore.device->GetCopyableFootprints(&d, 0, 1, 0, &it.foot, &it.rows, &it.rowBytes, &total);
        it.total = total;
        D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC bd = {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = total; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(lfCore.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                          IID_PPV_ARGS(it.back.put()))))
            return;
        it.width = static_cast<UINT>(d.Width);
        it.height = d.Height;
        it.format = d.Format;
        const bool move = state != D3D12_RESOURCE_STATE_COPY_SOURCE;
        if (move) { const auto b = Barrier(res, state, D3D12_RESOURCE_STATE_COPY_SOURCE); list->ResourceBarrier(1, &b); }
        D3D12_TEXTURE_COPY_LOCATION dst = {};
        dst.pResource = it.back.get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = it.foot;
        D3D12_TEXTURE_COPY_LOCATION src = {};
        src.pResource = res;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        if (move) { const auto b = Barrier(res, D3D12_RESOURCE_STATE_COPY_SOURCE, state); list->ResourceBarrier(1, &b); }
        c.items.push_back(std::move(it));
    };
    const D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_COPY_SOURCE;
    take("before_shown", beforeFull, rest);
    take("after_shown", afterFull, rest);
    if (beforeClean && afterClean)
    {
        take("before_hudless", beforeClean, rest);
        take("after_hudless", afterClean, rest);
    }
    if (g_opti_raw_velocity) take("mv_given", g_opti_raw_velocity, g_opti_raw_velocity_state);
    take("mv_used", g_opti_frame.velocity, g_opti_frame.velocityState);
    if (g_opti_frame.velocityBefore) take("mv_before", g_opti_frame.velocityBefore, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (g_opti_frame.depth) take("depth_after", g_opti_frame.depth, g_opti_frame.depthState);
    if (g_opti_frame.depthBefore) take("depth_before", g_opti_frame.depthBefore, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    char info[1024] = {};
    int at = snprintf(info, sizeof(info),
                      "mvScaleX=%.6f\nmvScaleY=%.6f\nmvWidth=%u\nmvHeight=%u\ndepthWidth=%u\ndepthHeight=%u\ninvertedDepth=%d\n"
                      "lowResMV=%d\njitteredMV=%d\njitterX=%.4f\njitterY=%.4f\nreset=%d\npairPx=%.1f\nmoments=",
                      g_opti_frame.mvScaleX, g_opti_frame.mvScaleY, g_opti_frame.velocityWidth, g_opti_frame.velocityHeight,
                      g_opti_frame.depthWidth, g_opti_frame.depthHeight, g_opti_frame.isInvertedDepth ? 1 : 0,
                      g_opti_frame.isLowResMV ? 1 : 0, g_opti_frame.isJitteredMV ? 1 : 0, g_opti_frame.jitterX, g_opti_frame.jitterY,
                      g_opti_frame.reset ? 1 : 0, pairPx);
    for (unsigned i = 0; i < count && at > 0 && at < static_cast<int>(sizeof(info)) - 16; ++i)
        at += snprintf(info + at, sizeof(info) - at, i ? ",%.4f" : "%.4f", moments[i]);
    c.info = std::string(info) + "\n";
    c.pending = true;
    c.justTaken = true;
    c.prefix.clear();
    c.seqLeft = asked ? 3 : 0;   // (r116: a key's capture: this pair and the three after it - about 450 MB)
    c.seqIndex = 1;
    c.due = asked ? now + 600000 : now + 2000;
    c.last = now;
    ++c.made;
    Trace("[capture] a pair moving %.0f px taken from the card (%zu pictures)", pairPx, c.items.size());
}

// r108b: the frames in between the engine made of the pair OptiGameCapture just took (COPY_SOURCE at rest), as
// made_<n>.raw - the generator's own answer, to compare with the same shaders run on the capture elsewhere.
static void OptiGameCaptureMade(ID3D12GraphicsCommandList *list, ID3D12Resource *const *frames, unsigned count)
{
    OptiCaptureState &c = g_capture;
    if (!c.pending || !c.justTaken || list == nullptr)
        return;
    c.justTaken = false;
    for (unsigned i = 0; i < count; ++i)
    {
        ID3D12Resource *res = frames[i];
        if (res == nullptr) continue;
        OptiCaptureItem it;
        char name[32] = {};
        snprintf(name, sizeof(name), "made_%u", i);
        it.name = c.prefix + name;
        const D3D12_RESOURCE_DESC d = res->GetDesc();
        UINT64 total = 0;
        lfCore.device->GetCopyableFootprints(&d, 0, 1, 0, &it.foot, &it.rows, &it.rowBytes, &total);
        it.total = total;
        D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC bd = {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = total; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(lfCore.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                          IID_PPV_ARGS(it.back.put()))))
            continue;
        it.width = static_cast<UINT>(d.Width);
        it.height = d.Height;
        it.format = d.Format;
        D3D12_TEXTURE_COPY_LOCATION dst = {};
        dst.pResource = it.back.get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = it.foot;
        D3D12_TEXTURE_COPY_LOCATION src = {};
        src.pResource = res;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        c.items.push_back(std::move(it));
    }
}

// The check of the game's motion vectors against the two real frames (CSMvCheck), once a pair; said in the engine's
// log once a second: which reading of them explains the frames best. before / after: the real frames (COPY_SOURCE).
static void OptiMvCheck(ID3D12GraphicsCommandList *list, ID3D12Resource *before, ID3D12Resource *after)
{
    if (!OptiGameAvailable() || list == nullptr || before == nullptr || after == nullptr)
        return;
    const auto ad = after->GetDesc();
    if (!OptiGameReady(static_cast<UINT>(ad.Width), ad.Height))
        return;
    OptiGamePipe &g = g_game;
    constexpr UINT kRing = 4, kBytes = 8 * 4;
    if (!g.sums)
    {
        D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC d = {};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = 256; d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1; d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(lfCore.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                          IID_PPV_ARGS(g.sums.put()))))
            return;
        D3D12_HEAP_PROPERTIES back = {D3D12_HEAP_TYPE_READBACK};
        d.Width = 256 * kRing;
        d.Flags = D3D12_RESOURCE_FLAG_NONE;
        if (FAILED(lfCore.device->CreateCommittedResource(&back, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                          IID_PPV_ARGS(g.sumsBack.put()))))
        {
            g.sums = nullptr;
            return;
        }
    }

    // What the copy four turns ago holds (done by now): added up, and told once a second.
    const UINT turn = g.checkTurn++;
    if (turn >= kRing)
    {
        const UINT slot = turn % kRing;
        D3D12_RANGE range = {slot * 256, slot * 256 + kBytes};
        UINT *read = nullptr;
        if (SUCCEEDED(g.sumsBack->Map(0, &range, reinterpret_cast<void **>(&read))) && read)
        {
            const UINT *v = reinterpret_cast<const UINT *>(reinterpret_cast<const BYTE *>(read) + slot * 256);
            for (int i = 0; i < 8; ++i) g.checkTotals[i] += v[i];
            g_opti_pair_px = v[5] ? v[6] / 10.0 / double(v[5]) * (double(v[5]) / (128.0 * 72.0) > 0.5 ? 1.0 : 0.0) : 0.0;
            ++g.checkFrames;
            D3D12_RANGE none = {0, 0};
            g.sumsBack->Unmap(0, &none);
        }
        const ULONGLONG now = GetTickCount64();
        if (now - g.checkTold >= 1000 && g.checkFrames > 0)
        {
            g.checkTold = now;
            const double n = double(g.checkFrames) * 128.0 * 72.0 * 1000.0;
            const double e[5] = {g.checkTotals[0] / n, g.checkTotals[1] / n, g.checkTotals[2] / n, g.checkTotals[3] / n, g.checkTotals[4] / n};
            int best = 0;
            for (int i = 1; i < 5; ++i) if (e[i] < e[best]) best = i;
            static const char *names[5] = {"not moved", "as given", "turned round", "half", "twice"};
            const double moving = g.checkTotals[5] / (double(g.checkFrames) * 128.0 * 72.0) * 100.0;
            const double pixels = g.checkTotals[5] ? g.checkTotals[6] / 10.0 / double(g.checkTotals[5]) : 0.0;
            Trace("[mv-check] the game's vectors against the two real frames (error, lower fits): not moved %.4f, as given %.4f, "
                  "turned round %.4f, half %.4f, twice %.4f -> best: %s; verified %.4f; %.0f%% of the picture moving, %.1f px on average (%u pairs)",
                  e[0], e[1], e[2], e[3], e[4], names[best], g.checkTotals[7] / n, moving, pixels, g.checkFrames);
            for (auto &t : g.checkTotals) t = 0;
            g.checkFrames = 0;
        }
    }

    const UINT step = lfCore.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT base = (g.slot % kOptiTables) * 16;
    g.slot = (g.slot + 1) % kOptiTables;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = g.heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = g.heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(base) * step;
    gpu.ptr += static_cast<UINT64>(base) * step;
    // (t2: the game's own vectors; t3: the verified ones - the same when there are none.)
    ID3D12Resource *vel = g_opti_raw_velocity != nullptr ? g_opti_raw_velocity : g_opti_frame.velocity;
    ID3D12Resource *verified = g_opti_frame.velocity;
    const auto vd = vel->GetDesc();
    const UINT mvW = g_opti_frame.velocityWidth > 0 ? g_opti_frame.velocityWidth : static_cast<UINT>(vd.Width);
    const UINT mvH = g_opti_frame.velocityHeight > 0 ? g_opti_frame.velocityHeight : vd.Height;
    for (ID3D12Resource *res : {before, after, vel, verified, static_cast<ID3D12Resource *>(nullptr)})
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        sd.Format = res ? OptiResolveSrvFormat(res->GetDesc().Format, false) : DXGI_FORMAT_R32_FLOAT;
        lfCore.device->CreateShaderResourceView(res, &sd, cpu);
        cpu.ptr += step;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    ud.Format = DXGI_FORMAT_R32_UINT;
    ud.Buffer.NumElements = 8;
    lfCore.device->CreateUnorderedAccessView(g.sums.get(), nullptr, &ud, cpu);
    cpu.ptr += step;
    D3D12_UNORDERED_ACCESS_VIEW_DESC none = {};
    none.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    none.Format = DXGI_FORMAT_R32_UINT;
    lfCore.device->CreateUnorderedAccessView(nullptr, nullptr, &none, cpu);
    cpu.ptr += step;
    lfCore.device->CreateUnorderedAccessView(nullptr, nullptr, &none, cpu);

    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const D3D12_RESOURCE_STATES velState = g_opti_raw_velocity != nullptr ? g_opti_raw_velocity_state : g_opti_frame.velocityState;
    const bool velBarrier = (velState & read) == 0;
    std::vector<D3D12_RESOURCE_BARRIER> open = {Barrier(before, D3D12_RESOURCE_STATE_COPY_SOURCE, read),
                                                Barrier(after, D3D12_RESOURCE_STATE_COPY_SOURCE, read)};
    if (velBarrier) open.push_back(Barrier(vel, velState, read));
    list->ResourceBarrier(static_cast<UINT>(open.size()), open.data());

    const float c[12] = {static_cast<float>(ad.Width), static_cast<float>(ad.Height), static_cast<float>(mvW), static_cast<float>(mvH),
                         g_opti_frame.mvScaleX, g_opti_frame.mvScaleY, 0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f};
    ID3D12DescriptorHeap *heaps[] = {g.heap.get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(g.root.get());
    list->SetComputeRoot32BitConstants(0, 12, c, 0);
    list->SetComputeRootDescriptorTable(1, gpu);
    list->SetPipelineState(g.mvClear.get());
    list->Dispatch(1, 1, 1);
    D3D12_RESOURCE_BARRIER between = {};
    between.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    between.UAV.pResource = g.sums.get();
    list->ResourceBarrier(1, &between);
    list->SetPipelineState(g.mvCheck.get());
    list->Dispatch(128 / 8, 72 / 8, 1);

    auto toCopy = Barrier(g.sums.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->ResourceBarrier(1, &toCopy);
    list->CopyBufferRegion(g.sumsBack.get(), (turn % kRing) * 256, g.sums.get(), 0, kBytes);
    auto toUav = Barrier(g.sums.get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->ResourceBarrier(1, &toUav);

    std::vector<D3D12_RESOURCE_BARRIER> shut = {Barrier(before, read, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                                Barrier(after, read, D3D12_RESOURCE_STATE_COPY_SOURCE)};
    if (velBarrier) shut.push_back(Barrier(vel, read, velState));
    list->ResourceBarrier(static_cast<UINT>(shut.size()), shut.data());
}

// Every game vector against the two real frames (CSGameVerify); the verified ones take the game's place for every
// generator (g_opti_frame.velocity) - SMFG, DLSS MFG, XeSS MFG. before / after: the real frames (COPY_SOURCE).
static void OptiGameVerify(ID3D12GraphicsCommandList *list, ID3D12Resource *before, ID3D12Resource *after)
{
    g_opti_raw_velocity = nullptr;
    // r109: off unless SM_VERIFY=1. Run on the capture of 08:37:21 (tools\capture\smfg_offline), its "not moving" won
    // on every plain surface in a fast turn - a wall's even concrete fits no motion about as well as its own - and the
    // wall's edge came out as bands of steps; with the game's vectors as given, a clean wall.
    static const bool wanted = [] { char v[4] = {}; return GetEnvironmentVariableA("SM_VERIFY", v, sizeof(v)) > 0 && v[0] == '1'; }();
    if (!wanted)
        return;
    if (!OptiGameAvailable() || list == nullptr || before == nullptr || after == nullptr)
        return;
    const auto ad = after->GetDesc();
    if (!OptiGameReady(static_cast<UINT>(ad.Width), ad.Height))
        return;
    OptiGamePipe &g = g_game;
    ID3D12Resource *vel = g_opti_frame.velocity;
    const auto vd = vel->GetDesc();
    const UINT mvW = g_opti_frame.velocityWidth > 0 ? g_opti_frame.velocityWidth : static_cast<UINT>(vd.Width);
    const UINT mvH = g_opti_frame.velocityHeight > 0 ? g_opti_frame.velocityHeight : vd.Height;
    if (!g.fixedVel || g.fixedW != mvW || g.fixedH != mvH)
    {
        g.fixedVel = nullptr;
        D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC d = {};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = mvW; d.Height = mvH; d.DepthOrArraySize = 1; d.MipLevels = 1;
        d.Format = DXGI_FORMAT_R16G16_FLOAT; d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(lfCore.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                                          nullptr, IID_PPV_ARGS(g.fixedVel.put()))))
            return;
        g.fixedW = mvW; g.fixedH = mvH;
    }

    const UINT step = lfCore.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT base = (g.slot % kOptiTables) * 16;
    g.slot = (g.slot + 1) % kOptiTables;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = g.heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = g.heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(base) * step;
    gpu.ptr += static_cast<UINT64>(base) * step;
    for (ID3D12Resource *res : {before, after, vel, static_cast<ID3D12Resource *>(nullptr), static_cast<ID3D12Resource *>(nullptr)})
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        sd.Format = res ? OptiResolveSrvFormat(res->GetDesc().Format, false) : DXGI_FORMAT_R32_FLOAT;
        lfCore.device->CreateShaderResourceView(res, &sd, cpu);
        cpu.ptr += step;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC none = {};
    none.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    none.Format = DXGI_FORMAT_R32_UINT;
    lfCore.device->CreateUnorderedAccessView(nullptr, nullptr, &none, cpu);
    cpu.ptr += step;
    none.Format = DXGI_FORMAT_R16G16_FLOAT;
    lfCore.device->CreateUnorderedAccessView(nullptr, nullptr, &none, cpu);
    cpu.ptr += step;
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    ud.Format = DXGI_FORMAT_R16G16_FLOAT;
    lfCore.device->CreateUnorderedAccessView(g.fixedVel.get(), nullptr, &ud, cpu);

    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const bool velBarrier = (g_opti_frame.velocityState & read) == 0;
    std::vector<D3D12_RESOURCE_BARRIER> open = {Barrier(before, D3D12_RESOURCE_STATE_COPY_SOURCE, read),
                                                Barrier(after, D3D12_RESOURCE_STATE_COPY_SOURCE, read),
                                                Barrier(g.fixedVel.get(), read, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
    if (velBarrier) open.push_back(Barrier(vel, g_opti_frame.velocityState, read));
    list->ResourceBarrier(static_cast<UINT>(open.size()), open.data());

    const float c[12] = {static_cast<float>(ad.Width), static_cast<float>(ad.Height), static_cast<float>(mvW), static_cast<float>(mvH),
                         g_opti_frame.mvScaleX, g_opti_frame.mvScaleY, 0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f};
    ID3D12DescriptorHeap *heaps[] = {g.heap.get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(g.root.get());
    list->SetComputeRoot32BitConstants(0, 12, c, 0);
    list->SetComputeRootDescriptorTable(1, gpu);
    list->SetPipelineState(g.verify.get());
    list->Dispatch((mvW + 7) / 8, (mvH + 7) / 8, 1);

    std::vector<D3D12_RESOURCE_BARRIER> shut = {Barrier(before, read, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                                Barrier(after, read, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                                Barrier(g.fixedVel.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, read)};
    if (velBarrier) shut.push_back(Barrier(vel, read, g_opti_frame.velocityState));
    list->ResourceBarrier(static_cast<UINT>(shut.size()), shut.data());

    // From here on every generator reads the verified vectors (same units, same size) - the check reads both.
    g_opti_raw_velocity = vel;
    g_opti_raw_velocity_state = g_opti_frame.velocityState;
    g_opti_frame.velocity = g.fixedVel.get();
    g_opti_frame.velocityState = read;
    g_opti_frame.velocityWidth = mvW;
    g_opti_frame.velocityHeight = mvH;
}

// The HUD over one frame in between (CSUiComposite). into: the frame (into_rest at rest); before / after: the real
// frames as shown and their HUDless pictures (all COPY_SOURCE at rest, the same size as into).
static bool OptiUiComposite(ID3D12GraphicsCommandList *list, ID3D12Resource *into, D3D12_RESOURCE_STATES into_rest, ID3D12Resource *beforeShown,
                            ID3D12Resource *afterShown, ID3D12Resource *beforeClean, ID3D12Resource *afterClean, float moment)
{
    if (list == nullptr || into == nullptr || !beforeShown || !afterShown || !beforeClean || !afterClean)
        return false;
    const auto od = into->GetDesc();
    const UINT w = static_cast<UINT>(od.Width), h = od.Height;
    if (afterShown->GetDesc().Width != od.Width || afterClean->GetDesc().Width != od.Width || !OptiGameReady(w, h))
        return false;
    OptiGamePipe &g = g_game;

    const UINT step = lfCore.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const UINT base = (g.slot % kOptiTables) * 16;
    g.slot = (g.slot + 1) % kOptiTables;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = g.heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = g.heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(base) * step;
    gpu.ptr += static_cast<UINT64>(base) * step;
    for (ID3D12Resource *res : {beforeShown, afterShown, beforeClean, afterClean, static_cast<ID3D12Resource *>(nullptr)})
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        sd.Format = res ? OptiResolveSrvFormat(res->GetDesc().Format, false) : DXGI_FORMAT_R32_FLOAT;
        lfCore.device->CreateShaderResourceView(res, &sd, cpu);
        cpu.ptr += step;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC none = {};
    none.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    none.Format = DXGI_FORMAT_R32_UINT;
    lfCore.device->CreateUnorderedAccessView(nullptr, nullptr, &none, cpu);
    cpu.ptr += step;
    none.Format = DXGI_FORMAT_R16G16_FLOAT;
    lfCore.device->CreateUnorderedAccessView(nullptr, nullptr, &none, cpu);
    cpu.ptr += step;
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    ud.Format = OptiResolveSrvFormat(od.Format, false);
    lfCore.device->CreateUnorderedAccessView(into, nullptr, &ud, cpu);

    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    D3D12_RESOURCE_BARRIER open[5] = {Barrier(beforeShown, D3D12_RESOURCE_STATE_COPY_SOURCE, read),
                                      Barrier(afterShown, D3D12_RESOURCE_STATE_COPY_SOURCE, read),
                                      Barrier(beforeClean, D3D12_RESOURCE_STATE_COPY_SOURCE, read),
                                      Barrier(afterClean, D3D12_RESOURCE_STATE_COPY_SOURCE, read),
                                      Barrier(into, into_rest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
    list->ResourceBarrier(5, open);
    const float c[12] = {static_cast<float>(w), static_cast<float>(h), 1.0f, 1.0f, 1.0f, 1.0f, moment, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f};
    ID3D12DescriptorHeap *heaps[] = {g.heap.get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(g.root.get());
    list->SetComputeRoot32BitConstants(0, 12, c, 0);
    list->SetComputeRootDescriptorTable(1, gpu);
    list->SetPipelineState(g.uiComposite.get());
    list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    D3D12_RESOURCE_BARRIER shut[5] = {Barrier(beforeShown, read, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                      Barrier(afterShown, read, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                      Barrier(beforeClean, read, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                      Barrier(afterClean, read, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                      Barrier(into, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, into_rest)};
    list->ResourceBarrier(5, shut);
    return true;
}

// NODIX: running in NODIX_Host64 for a 32-bit DX9 game (set by the host before it loads OptiScaler; the DXGI hooks set
// swapchainInteropApi back to None for the host's own swapchain, so it is read from the environment).
static bool NodixDx9Bridge()
{
    static const bool bridge = []
    {
        wchar_t mode[32] = {};
        return GetEnvironmentVariableW(L"NODIX_HOST_MODE", mode, 32) > 0 && wcscmp(mode, L"DX9_X86") == 0;
    }();
    return bridge;
}

// NODIX: where DLSS 5 runs in the engine's way. OptiScaler's own DLSS 5 runs beside the upscaler; a DX9 game (the
// bridge) and a game Super Motion tracks by itself with no upscaler in it (SM Tracking) make no upscaler call, so it
// never starts there. (r133: SM Tracking games too, while OptiScaler has no upscaler feature - one with an upscaler
// keeps OptiScaler's own, so the two never run together.)
static bool EngineDlss5Route(Config* cfg)
{
    if (NodixDx9Bridge())
        return true;
    return cfg->SM_Tracking.value_or_default() && State::Instance().currentFeature == nullptr;
}

// NODIX: DLSS 5 the engine's way (lf_dlss5.inl: on the picture - the user's screen size, times the tab's "Model
// resolution" - with the engine's own motion), on each real frame, with the DLSS 5 tab's settings. Frame generation
// keeps its own lower size. nvngx_dlssnr.dll is looked for beside the game and OptiScaler.
static void SyncDlss5ForEngine(Config* cfg)
{
    if (!cfg->DlssNrEnabled.value_or_default() || !EngineDlss5Route(cfg))
    {
        // turned off in the DLSS 5 tab: back to the upscaler picked for Super Motion
        if (smOpt.upscaler.load() == 7)
            smOpt.upscaler.store(std::clamp(cfg->SM_Upscaler.value_or_default(), 0, 5));
        return;
    }

    static bool searched = false;
    static std::string found;
    if (!searched)
    {
        searched = true;
        std::vector<std::filesystem::path> dirs;
        wchar_t cwd[MAX_PATH] = {};
        if (GetCurrentDirectoryW(MAX_PATH, cwd) > 0)
            dirs.emplace_back(cwd);
        if (cfg->MainDllPath.has_value())
            dirs.emplace_back(cfg->MainDllPath.value());
        for (const auto& p : State::Instance().NVNGX_FeatureInfo_Paths)
            dirs.emplace_back(p);
        for (const auto& d : dirs)
        {
            std::error_code ec;
            const auto dll = d / L"nvngx_dlssnr.dll";
            if (std::filesystem::exists(dll, ec))
            {
                found = wstring_to_string(dll.wstring());
                break;
            }
        }
        if (found.empty())
            Trace("[dlss5] %s: nvngx_dlssnr.dll not found beside the game or OptiScaler - DLSS 5 stays off",
                  NodixDx9Bridge() ? "DX9 bridge" : "SM Tracking");
        else
            Trace("[dlss5] %s: DLSS 5 on each real frame at the screen's size (%s)",
                  NodixDx9Bridge() ? "DX9 bridge" : "SM Tracking", found.c_str());
    }
    if (found.empty())
        return;

    Dlss5SetDll(found.c_str());
    smOpt.upscaler.store(7);
    smOpt.dlss5_model.store(static_cast<int>(std::min<uint32_t>(cfg->DlssNrPreset.value_or_default(), 1u)));
    smOpt.dlss5_style.store(static_cast<int>(std::min<uint32_t>(cfg->DlssNrStyle.value_or_default(), 2u)));
    smOpt.dlss5_passes.store(std::clamp(static_cast<int>(cfg->DlssNrPasses.value_or_default()), 1, 6));
    smOpt.dlss5_scale.store(std::clamp(static_cast<int>(std::lround(cfg->DlssNrWorkingScale.value_or_default() * 100.0f)), 25, 100));
    smOpt.dlss5_intensity.store(std::clamp(static_cast<int>(std::lround(cfg->DlssNrIntensity.value_or_default() * 100.0f)), 0, 300));
    smOpt.dlss5_tone.store(std::clamp(static_cast<int>(std::lround(cfg->DlssNrLocalTone.value_or_default() * 100.0f)), 0, 200));
    smOpt.dlss5_structure.store(std::clamp(static_cast<int>(std::lround(cfg->DlssNrLocalStructure.value_or_default() * 100.0f)), 0, 200));
}

void SuperMotionFG_Dx12::SyncOptionsFromConfig()
{
    auto* cfg = Config::Instance();
    if (!cfg)
        return;

    // OptiScaler's FG switch alone (menu slider, FG hotkey, "Default = follow the game"). [SuperMotion] Enabled in
    // the ini is no longer a second switch: with both, the hotkey turned FG on while Super Motion stayed off.
    const bool enabled = cfg->IsFGEnabled();
    smOpt.mfg.store(enabled ? 1 : 0);

    // Engine selection:
    // 0 = SMFG 1.3 (Fluid Motion)
    // 1 = SMFG 1.3 (Triangle Mesh 3DRS)
    // 2 = SMAI 1.0 (SMFG Net DirectML)
    // 3 = SMAI 1.0 (RIFE 4.25 lite DirectML)
    // 4 = DLSS MFG (Super Motion Engine)
    // 5 = XeSS MFG (Super Motion Engine)
    // 6 = FSR MFG (maps to SMFG 1.3 Fluid Motion when inside SuperMotionSwapChain)
    const int rawEngine = cfg->SM_Engine.value_or_default();
    // NODIX r139: FSR MFG reaching the engine with the game's own inputs (Upscaler / FSR-FG / XeFG - SM_OptiFgRoute
    // off) runs XeSS MFG on Intel's library, any card, x2-x6, as in r129 (2026-11-16, the build users found smoothest);
    // on Super Motion's own motion (SM Tracking, the DX9 bridge) it stays SMFG (r130-r138).
    const bool ownMotionInput = NodixDx9Bridge() || cfg->SM_Tracking.value_or_default();
    int engine = (rawEngine == 6) ? (ownMotionInput ? 0 : 5) : std::clamp(rawEngine, 0, 5);
    // NODIX r140: DLSS MFG on every RTX card and only there (a GTX - Pascal, or a GTX 16 Turing - has no Tensor Cores
    // for DLSS-G): elsewhere XeSS MFG on Intel's library (DP4a)
    const bool isRtx = GpuIsRtx(IdentifyGpu::getPrimaryGpu());
    if (engine == 4 && !isRtx)
        engine = 5;

    // NODIX r134: DLSS / XeSS MFG on Super Motion's own motion - SM Tracking and the DX9 bridge, where the game gives
    // no motion vectors, depth or Streamline - as the MFG SUPER MOTION app runs them on a captured picture. (r131
    // forced SMFG in the DX9 bridge: DLSS-G answered CreateFeature 0xBAD0000B there. The cause was the runtime, not the
    // motion: with no nvngx_dlssg.dll beside the exe NGX took the driver's 310.2.1, a generation-A runtime the RTX 20/30
    // package refuses - lf_ngx.inl now hands NGX the bundled 310.9.16.) Should the runtime still make no frame
    // generation (g_fg.failed), SMFG takes over for that choice - frames in between rather than none - until another
    // engine is picked; the saved choice stays as it is.
    {
        static int hwFallbackEngine = -1;
        if (hwFallbackEngine >= 0 && rawEngine != hwFallbackEngine)
            hwFallbackEngine = -1;   // another choice: tried afresh
        const bool ownMotion = NodixDx9Bridge() || cfg->SM_Tracking.value_or_default();
        if (engine >= 4 && hwFallbackEngine < 0 && ownMotion && g_generator != 2 && g_fg.failed)
        {
            hwFallbackEngine = rawEngine;
            LOG_WARN("[SuperMotion] engine {} could not make frame generation on Super Motion's own motion here - SMFG 1.4 takes over",
                     rawEngine);
            Trace("[SuperMotion] engine %d: the runtime made no frame generation here - SMFG takes over", rawEngine);
        }
        if (engine >= 4 && hwFallbackEngine == rawEngine)
            engine = 0;

        // XeSS MFG on Intel's library in a 64-bit DX9 game bridged in its own process: the library's own swap chain
        // (on its hidden window) and the game's DXGI swap chain in one process - the next Present of the game's took an
        // access violation inside dxgi.dll (Outlast, r134, with and without the Steam overlay drawing). In
        // NODIX_Host64 (32-bit DX9) it runs: Hitman, 6X, 30 real + 150 made. Until that is found, SMFG runs there.
        if (engine == 5 && State::Instance().nodixDx9InProcess && !cfg->SM_XessTensor.value_or_default())
        {
            static bool told = false;
            if (!told)
            {
                told = true;
                LOG_WARN("[SuperMotion] XeSS MFG in a 64-bit DX9 game (in its own process) is not ready - SMFG 1.4 runs");
                Trace("[SuperMotion] XeSS MFG in a 64-bit DX9 game in its own process: not ready, SMFG runs");
            }
            engine = 0;
        }
    }
    g_opti_raster = cfg->SM_Raster.value_or_default();   // (r122: SMFG Raster, experimental)
    if (engine == 0)
    {
        g_generator = 2; // MSM
        smOpt.msm_tri.store(0);
        smOpt.msm_ai.store(0);
    }
    else if (engine == 1)
    {
        g_generator = 2; // MSM
        smOpt.msm_tri.store(1);
        smOpt.msm_ai.store(0);
    }
    else if (engine == 2)
    {
        g_generator = 2; // MSM
        smOpt.msm_tri.store(0);
        smOpt.msm_ai.store(1);
    }
    else if (engine == 3)
    {
        // (RIFE is not offered in OptiScaler: an old config that asks for it runs SMAI's own network.)
        g_generator = 2; // MSM
        smOpt.msm_tri.store(0);
        smOpt.msm_ai.store(1);
    }
    else if (engine == 4)
    {
        g_generator = 0; // DLSS
        smOpt.msm_tri.store(cfg->SM_TriFeedHwMfg.value_or_default() ? 1 : 0);
        smOpt.msm_ai.store(0);
    }
    else if (engine == 5)
    {
        g_generator = 1; // XeSS
        smOpt.msm_tri.store(cfg->SM_TriFeedHwMfg.value_or_default() ? 1 : 0);
        smOpt.msm_ai.store(0);
    }

    // (SMFG up to 12X; the others up to 6X.)
    const int multMost = (engine == 0 || engine == 1) ? 12 : 6;
    int mult = std::clamp(cfg->SM_Multiplier.value_or_default(), 2, multMost);
    if (cfg->FGFollowsGame())
    {
        const int gameCount = cfg->FGInterpolationCount(mult - 1);
        if (gameCount > 0)
            mult = std::clamp(gameCount + 1, 2, multMost);
    }
    smOpt.multiplier.store(mult);
    smOpt.ratio.store(std::clamp(cfg->SM_Ratio.value_or_default(), 0, 60));
    smOpt.adaptive.store(std::clamp(cfg->SM_Adaptive.value_or_default(), 0, 1000));
    smOpt.msm_search.store(cfg->SM_SearchMode.value_or_default() ? 1 : 0);
    smOpt.flow.store(std::clamp(cfg->SM_FlowScale.value_or_default(), 10, 100));
    const int gameType = std::clamp(cfg->SM_GameType.value_or_default(), 0, 6);
    smOpt.game.store(gameType == 6 ? kGameAsSet : gameType);
    smOpt.fixed_beat.store(cfg->SM_FixedBeat.value_or_default() ? 1 : 0);
    smOpt.smooth.store(cfg->SM_UltraSmooth.value_or_default() ? 1 : 0);
    smOpt.queue.store(std::clamp(cfg->SM_QueueTarget.value_or_default(), 0, 2));
    smOpt.screen_limit.store(cfg->SM_ScreenLimit.value_or_default() ? 1 : 0);
    smOpt.frame_limit.store(std::clamp(cfg->SM_FrameLimit.value_or_default(), 0, 360));
    smOpt.guard.store(cfg->SM_FastMotionGuard.value_or_default() ? 1 : 0);
    smOpt.still.store(cfg->SM_KeepStillPixels.value_or_default() ? 1 : 0);
    smOpt.hud_ai.store(cfg->SM_HudProtection.value_or_default() ? 1 : 0);

    smOpt.tri_pitch.store(std::clamp(cfg->SM_TriPitch.value_or_default(), 4, 32));
    smOpt.tri_rounds.store(std::clamp(cfg->SM_TriRounds.value_or_default(), 1, 8));
    smOpt.tri_fine.store(std::clamp(cfg->SM_TriFine.value_or_default(), 0, 4));
    smOpt.tri_full.store(std::clamp(cfg->SM_TriFull.value_or_default(), 0, 4));
    smOpt.tri_home.store(std::clamp(cfg->SM_TriHome.value_or_default(), 0, 16));
    smOpt.tri_top.store(std::clamp(cfg->SM_TriTop.value_or_default(), 1, 4));
    smOpt.tri_exact.store(std::clamp(cfg->SM_TriExact.value_or_default(), 0, 6));
    smOpt.tri_relax.store(std::clamp(cfg->SM_TriRelax.value_or_default(), 0, 6));

    smOpt.dlssg_preset.store(std::clamp(cfg->SM_DlssgPreset.value_or_default(), 0, 3));
    // XeSS MFG on the Tensor Cores is reached through the NGX core (the compatibility package takes the evaluation
    // over - lf_dlssg_compat.inl, FgXessTensor): the NGX route (generator 0) with the flag, as the app had it. With the
    // flag but Intel's own library (generator 1) it did nothing at all.
    bool tensor = engine == 5 && cfg->SM_XessTensor.value_or_default();
    if (!isRtx && (engine == 4 || tensor))
    {
        g_generator = 1; // XeSS MFG (XMX / DP4a) fallback on cards without Tensor Cores (r140: GTX too)
        tensor = false;
    }
    smOpt.xess_tensor.store(tensor ? 1 : 0);
    g_xess_tensor = tensor;
    if (tensor)
        g_generator = 0;

    smOpt.aml.store(cfg->SM_AmlEnabled.value_or_default() ? 1 : 0);
    smOpt.aml_flow.store(cfg->SM_AmlAutoScale.value_or_default() ? 1 : 0);

    smOpt.upscaler.store(std::clamp(cfg->SM_Upscaler.value_or_default(), 0, 5));
    SyncDlss5ForEngine(cfg);
    smOpt.sharpness.store(std::clamp(cfg->SM_Sharpness.value_or_default(), 0, 100));
    smOpt.smsr_strength.store(std::clamp(cfg->SM_SmsrStrength.value_or_default(), 0, 200));
    smOpt.over_sharpness.store(std::clamp(cfg->SM_OverSharpness.value_or_default(), 0, 100));
    smOpt.bloom.store(std::clamp(cfg->SM_Bloom.value_or_default(), 0, 100));
    smOpt.bloom_wide.store(std::clamp(cfg->SM_BloomWide.value_or_default(), 0, 100));

    smOpt.vrr.store(cfg->SM_Vrr.value_or_default() ? 1 : 0);
    smOpt.sync.store(std::clamp(cfg->SM_SyncMode.value_or_default(), 0, 4));
    smOpt.low_latency.store(cfg->SM_LowLatency.value_or_default() ? 1 : 0);
    smOpt.hdr.store(cfg->SM_Hdr.value_or_default() ? 1 : 0);
    smOpt.counter.store(std::clamp(cfg->SM_OnScreenCounter.value_or_default(), 0, 2));
}

void SuperMotionFG_Dx12::GetLiveStatus(int& outBaseFps, int& outShownFps, std::string& outEngineName,
                                       std::string& outMfgState, std::string& outAmlState, std::string& outVrrState,
                                       std::string* outNativeInputs)
{
    {
        std::lock_guard<std::mutex> hold(g_status_lock);
        outBaseFps = g_sm_live_status.base_fps;
        outShownFps = g_sm_live_status.shown_fps;
        outMfgState = g_sm_live_status.mfg_state;
        outAmlState = g_sm_live_status.aml_state;
        outVrrState = g_sm_live_status.vrr_state;
    }

    if (outNativeInputs != nullptr)
    {
        std::lock_guard<std::mutex> lock(g_opti_status_mutex);
        *outNativeInputs = g_opti_native_status;
    }

    if (g_generator == 2)
    {
        const int ai = smOpt.msm_ai.load();
        if (ai == 1)
            outEngineName = "SMAI 1.0 (SMFG Net DirectML)";
        else if (ai == 2)
            outEngineName = "SMAI 1.0 (RIFE 4.25 lite DirectML)";
        else if (smOpt.msm_tri.load())
            outEngineName = "SMFG 1.3 (Triangle Mesh 3DRS)";
        else
            outEngineName = "SMFG 1.3 (Fluid Motion)";
    }
    else if (g_generator == 1)
    {
        outEngineName = "XeSS MFG (XMX / DP4a)";
    }
    else if (g_xess_tensor)
    {
        outEngineName = "XeSS MFG (NVIDIA Tensor Cores)";
    }
    else
    {
        outEngineName = "NVIDIA DLSS MFG (Super Motion)";
    }
}

void SuperMotionFG_Dx12::ResetCurrentGameAml()
{
    if (g_learn.game[0])
        LearnForget(g_learn.game);
}

SuperMotionSwapChain::SuperMotionSwapChain(IDXGISwapChain1* real, ID3D12Device* device, ID3D12CommandQueue* gameQueue,
                                           ID3D12CommandQueue* computeQueue, ID3D12CommandQueue* presentQueue,
                                           HWND hwnd, const DXGI_SWAP_CHAIN_DESC1& gameDesc)
    : _real(real), _device(device), _gameQueue(gameQueue), _computeQueue(computeQueue), _presentQueue(presentQueue),
      _hwnd(hwnd), _gameBufferCount(std::clamp(gameDesc.BufferCount, 2u, kMaxBuffers)), _gameFormat(gameDesc.Format),
      _gameFlags(gameDesc.Flags), _width(gameDesc.Width), _height(gameDesc.Height)
{
    _real->AddRef();
    _device->AddRef();
    _gameQueue->AddRef();
    _computeQueue->AddRef();
    _presentQueue->AddRef();

    _real->QueryInterface(IID_PPV_ARGS(&_real3));

    if (_width == 0 || _height == 0)
    {
        DXGI_SWAP_CHAIN_DESC1 realDesc {};
        if (_real->GetDesc1(&realDesc) == S_OK)
        {
            _width = realDesc.Width;
            _height = realDesc.Height;
        }
    }

    DXGI_SWAP_CHAIN_DESC1 realDesc {};
    if (_real->GetDesc1(&realDesc) == S_OK && (realDesc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT))
    {
        IDXGISwapChain2* sc2 = nullptr;
        if (_real->QueryInterface(IID_PPV_ARGS(&sc2)) == S_OK)
        {
            _realWaitable = sc2->GetFrameLatencyWaitableObject();
            sc2->Release();
        }
    }

    if (_gameFlags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT)
        _gameWaitable = CreateSemaphoreW(nullptr, _gameBufferCount, LONG_MAX, nullptr);

    _device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&_gameFence));

    for (UINT i = 0; i < kMaxBuffers; ++i)
        _device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&_copyAlloc[i]));

    if (_copyAlloc[0] != nullptr)
    {
        if (SUCCEEDED(_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, _copyAlloc[0], nullptr,
                                                 IID_PPV_ARGS(&_copyList))))
        {
            _copyList->Close();
        }
    }

    if (!CreateGameBuffers(_gameBufferCount, _width, _height, _gameFormat))
    {
        LOG_ERROR("[SuperMotion] Failed to create virtual game backbuffers");
        return;
    }

    SuperMotionFG_Dx12::SyncOptionsFromConfig();
    _engineReady = EnsureSuperMotionEngine(_width, _height, _gameFormat);
}

SuperMotionSwapChain::~SuperMotionSwapChain()
{
    DrainAllQueues();
    ShutdownSuperMotionEngine();
    ReleaseGameBuffers();

    if (_copyList != nullptr)
        _copyList->Release();

    for (UINT i = 0; i < kMaxBuffers; ++i)
    {
        if (_copyAlloc[i] != nullptr)
            _copyAlloc[i]->Release();
    }

    if (_gameFence != nullptr)
        _gameFence->Release();

    if (_realWaitable != nullptr)
        CloseHandle(_realWaitable);

    if (_gameWaitable != nullptr)
        CloseHandle(_gameWaitable);

    if (_real3 != nullptr)
        _real3->Release();

    if (_real != nullptr)
        _real->Release();

    if (_presentQueue != nullptr)
        _presentQueue->Release();

    if (_computeQueue != nullptr)
        _computeQueue->Release();

    if (_gameQueue != nullptr)
        _gameQueue->Release();

    if (_device != nullptr)
        _device->Release();
}

bool SuperMotionSwapChain::CreateGameBuffers(UINT count, UINT width, UINT height, DXGI_FORMAT format)
{
    D3D12_HEAP_PROPERTIES heap {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    DXGI_FORMAT resourceFormat = format;
    if (format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
        resourceFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    else if (format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
        resourceFormat = DXGI_FORMAT_B8G8R8A8_UNORM;

    D3D12_RESOURCE_DESC desc {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = resourceFormat;
    desc.SampleDesc.Count = 1;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    for (UINT i = 0; i < count; ++i)
    {
        HRESULT hr = _device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_PRESENT,
                                                      nullptr, IID_PPV_ARGS(&_buffers[i]));
        if (FAILED(hr))
        {
            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            hr = _device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_PRESENT,
                                                  nullptr, IID_PPV_ARGS(&_buffers[i]));
            if (FAILED(hr))
            {
                LOG_ERROR("[SuperMotion] CreateCommittedResource buffer {} failed: {:X}", i, (UINT) hr);
                ReleaseGameBuffers();
                return false;
            }
        }
    }

    _index = 0;
    return true;
}

void SuperMotionSwapChain::ReleaseGameBuffers()
{
    for (UINT i = 0; i < kMaxBuffers; ++i)
    {
        if (_buffers[i] != nullptr)
        {
            _buffers[i]->Release();
            _buffers[i] = nullptr;
        }
    }
}

void SuperMotionSwapChain::DrainAllQueues()
{
    if (_device == nullptr)
        return;

    ID3D12Fence* fence = nullptr;
    if (FAILED(_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
        return;

    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    UINT64 val = 0;
    ID3D12CommandQueue* queues[] = { _gameQueue, _computeQueue, _presentQueue };

    for (auto* q : queues)
    {
        if (q != nullptr && SUCCEEDED(q->Signal(fence, ++val)))
        {
            if (fence->GetCompletedValue() < val && ev != nullptr)
            {
                fence->SetEventOnCompletion(val, ev);
                WaitForSingleObject(ev, 2000);
            }
        }
    }

    if (ev != nullptr)
        CloseHandle(ev);
    fence->Release();
}

bool SuperMotionSwapChain::EnsureSuperMotionEngine(UINT width, UINT height, DXGI_FORMAT format)
{
    std::lock_guard<std::mutex> lock(g_inproc_mutex);

    if (width == 0 || height == 0 || _real3 == nullptr)
        return false;

    DXGI_FORMAT bridgeFormat = format;
    if (format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
        bridgeFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    else if (format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
        bridgeFormat = DXGI_FORMAT_B8G8R8A8_UNORM;

    // One-time initialization of lfCore using the game's device and our high-priority queues
    if (lfCore.device != _device)
    {
        TraceOpen();
        dlssgpreset::Apply(smOpt.dlssg_preset.load());

        lfCore.device = _device;
        lfCore.direct_queue = _computeQueue;
        lfCore.show_queue = _presentQueue;

        // The game's card, as the app's worker kept it (lf_gpu_core.inl): without it the engine took every card
        // for "CUDA SM0" - no RTX 20/30 compatibility package, no RTX 40 unlock, DLSS MFG refused.
        if (lfCard.adapter == nullptr && DxgiProxy::CreateDxgiFactory1_() != nullptr)
        {
            ScopedSkipParentWrapping skipWrapping {};
            IDXGIFactory1* factory1 = nullptr;
            if (SUCCEEDED(DxgiProxy::CreateDxgiFactory1_()(__uuidof(IDXGIFactory1), &factory1)) && factory1 != nullptr)
            {
                IDXGIFactory4* factory4 = nullptr;
                if (SUCCEEDED(factory1->QueryInterface(IID_PPV_ARGS(&factory4))))
                {
                    if (FAILED(factory4->EnumAdapterByLuid(_device->GetAdapterLuid(), IID_PPV_ARGS(&lfCard.adapter))))
                        lfCard.adapter = nullptr;
                    factory4->Release();
                }
                factory1->Release();
            }

            DXGI_ADAPTER_DESC1 desc {};
            if (lfCard.adapter != nullptr && SUCCEEDED(lfCard.adapter->GetDesc1(&desc)))
                Trace("[card] the game's card: %ls, vendor 0x%04X, CUDA SM%d", desc.Description, desc.VendorId,
                      FgComputeCapability());
        }

        for (int i = 0; i < GpuCore::kRing; ++i)
        {
            if (FAILED(_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&lfCore.allocators[i]))))
                return false;
            lfCore.allocator_mark[i] = 0;
        }
        lfCore.ring_slot = 0;
        g_cmd_carried = false;

        if (FAILED(_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, lfCore.allocators[0], nullptr,
                                              IID_PPV_ARGS(&lfCore.cmd))))
            return false;
        lfCore.cmd->Close();

        if (FAILED(_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&lfCore.timeline))))
            return false;
        lfCore.timeline_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        lfCore.timeline_value = 0;

        if (!SwizzleReady())
            return false;

        ShaderWarmStart();
    }

    const UINT pic_scale = (smOpt.upscaler.load() == 5) ? 2u : 1u;
    const int flow_share = FlowShare();

    if (g_inproc_w == width && g_inproc_h == height && g_inproc_format == bridgeFormat &&
        g_inproc_pic_scale == pic_scale && g_inproc_flow_share == flow_share && lfCap.bridge12 != nullptr &&
        lfCap.rgba != nullptr && g_inproc_pipe.picture.gpu_tex != nullptr)
    {
        return true;
    }

    CmdCarryFlush();
    FgCollect();
    CloseFgResources();
    CmdDrain();
    LumaStop();
    PipelineRelease(g_inproc_pipe);

    if (lfCap.bridge12 != nullptr)
    {
        lfCap.bridge12->Release();
        lfCap.bridge12 = nullptr;
    }
    if (lfCap.rgba != nullptr)
    {
        lfCap.rgba->Release();
        lfCap.rgba = nullptr;
    }

    // Bind lfShow to our real swapchain (_real3)
    lfShow.chain = _real3;
    lfShow.hwnd = _hwnd;
    lfShow.thread = nullptr;
    lfShow.thread_id = 0;
    lfShow.w = width * pic_scale;
    lfShow.h = height * pic_scale;
    lfShow.bw = width;
    lfShow.bh = height;
    lfShow.upscaling = (pic_scale > 1u);
    lfShow.vrr = VrrWanted();
    lfShow.low_latency = LowLatencyWanted();

    DXGI_SWAP_CHAIN_DESC1 realDesc {};
    if (SUCCEEDED(_real3->GetDesc1(&realDesc)))
    {
        lfShow.tearing = (realDesc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0;
        lfShow.tear_asked = lfShow.tearing;
    }
    lfShow.visible = true;
    lfShow.revealed = true;
    lfShow.stale = false;

    // Configure lfCap for in-process frame delivery
    lfCap.window = _hwnd;
    lfCap.window_live = true;
    lfCap.window_dxgi = false;
    lfCap.live = false;
    lfCap.upside_down = false;
    lfCap.monitor = MonitorFromWindow(_hwnd, MONITOR_DEFAULTTONEAREST);
    lfCap.display = HdrDisplayOf(lfCap.monitor);
    lfCap.w = width;
    lfCap.h = height;

    lfHdr.float_frames = (bridgeFormat == DXGI_FORMAT_R16G16B16A16_FLOAT);
    lfHdr.keep = lfHdr.float_frames && HdrSwitchOn() && lfCap.display.hdr_on;

    D3D12_HEAP_PROPERTIES vramHeap = { D3D12_HEAP_TYPE_DEFAULT };
    D3D12_RESOURCE_DESC bridgeDesc = {};
    bridgeDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    bridgeDesc.Width = width;
    bridgeDesc.Height = height;
    bridgeDesc.DepthOrArraySize = 1;
    bridgeDesc.MipLevels = 1;
    bridgeDesc.Format = bridgeFormat;
    bridgeDesc.SampleDesc.Count = 1;
    bridgeDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    bridgeDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

    if (FAILED(_device->CreateCommittedResource(&vramHeap, D3D12_HEAP_FLAG_NONE, &bridgeDesc,
                                                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&lfCap.bridge12))))
    {
        LOG_ERROR("[SuperMotion] Failed to create bridge12 texture");
        return false;
    }

    D3D12_RESOURCE_DESC rgbaDesc = bridgeDesc;
    rgbaDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rgbaDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    if (FAILED(_device->CreateCommittedResource(&vramHeap, D3D12_HEAP_FLAG_NONE, &rgbaDesc,
                                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                IID_PPV_ARGS(&lfCap.rgba))))
    {
        LOG_ERROR("[SuperMotion] Failed to create rgba texture");
        return false;
    }

    g_smsr_capture = (pic_scale == 2u);
    const UINT picW = width * pic_scale;
    const UINT picH = height * pic_scale;
    UINT workW = 0, workH = 0;
    const double workRatio = std::clamp(flow_share, 10, 100) / 100.0;
    workW = std::min(3840u, static_cast<UINT>(picW * workRatio) & ~1u);
    workH = std::min(2160u, static_cast<UINT>(picH * workRatio) & ~1u);
    ClampWorkSize(picW, picH, workW, workH);
    const bool stretched = (workW != picW || workH != picH);

    if (!PipelineBuild(g_inproc_pipe, workW, workH, stretched ? picW : 0, stretched ? picH : 0))
    {
        LOG_ERROR("[SuperMotion] Failed to build SuperMotion pipeline");
        return false;
    }

    UINT lumaW = 0, lumaH = 0;
    LumaSizeFor(picW, picH, lumaW, lumaH);
    LumaStart(lumaW, lumaH);
    LearnGame(_hwnd, width, height);

    g_inproc_w = width;
    g_inproc_h = height;
    g_inproc_format = bridgeFormat;
    g_inproc_pic_scale = pic_scale;
    g_inproc_flow_share = flow_share;

    LOG_INFO("[SuperMotion] Engine initialized in-process at {}x{} (work {}x{}, flow {}%)", width, height, workW, workH,
             flow_share);
    return true;
}

void SuperMotionSwapChain::ShutdownSuperMotionEngine()
{
    std::lock_guard<std::mutex> lock(g_inproc_mutex);

    if (lfCore.device == nullptr)
        return;

    CmdCarryFlush();
    FgCollect();
    CloseFgResources();
    CmdDrain();
    OptiNativePipeRelease();
    LearnClose();
    LumaStop();
    Dlss5Close();
    GameSrDrop(); // NODIX r138k
    PipelineRelease(g_inproc_pipe);
    HdrRelease();
    if (g_native_copy != nullptr) // NODIX r138j
    {
        g_native_copy->Release();
        g_native_copy = nullptr;
        g_native_copy_w = g_native_copy_h = 0;
    }

    if (lfCap.bridge12 != nullptr)
    {
        lfCap.bridge12->Release();
        lfCap.bridge12 = nullptr;
    }
    if (lfCap.rgba != nullptr)
    {
        lfCap.rgba->Release();
        lfCap.rgba = nullptr;
    }
    if (lfCap.swz_pso != nullptr)
    {
        lfCap.swz_pso->Release();
        lfCap.swz_pso = nullptr;
    }
    if (lfCap.swz_root != nullptr)
    {
        lfCap.swz_root->Release();
        lfCap.swz_root = nullptr;
    }
    if (lfCap.swz_heap != nullptr)
    {
        lfCap.swz_heap->Release();
        lfCap.swz_heap = nullptr;
    }

    if (lfCore.cmd != nullptr)
    {
        lfCore.cmd->Release();
        lfCore.cmd = nullptr;
    }
    for (int i = 0; i < GpuCore::kRing; ++i)
    {
        if (lfCore.allocators[i] != nullptr)
        {
            lfCore.allocators[i]->Release();
            lfCore.allocators[i] = nullptr;
        }
    }
    if (lfCore.timeline != nullptr)
    {
        lfCore.timeline->Release();
        lfCore.timeline = nullptr;
    }
    if (lfCore.timeline_event != nullptr)
    {
        CloseHandle(lfCore.timeline_event);
        lfCore.timeline_event = nullptr;
    }

    lfShow.chain = nullptr;
    lfCore.device = nullptr;
    lfCore.direct_queue = nullptr;
    lfCore.show_queue = nullptr;
    g_inproc_w = 0;
    g_inproc_h = 0;
    g_inproc_format = DXGI_FORMAT_UNKNOWN;
    _engineReady = false;
}

void SuperMotionSetBridgeDepth(ID3D12Resource* depth, UINT width, UINT height, bool inverted)
{
    std::lock_guard<std::mutex> lock(g_bridge_depth_mutex);
    g_bridge_depth = {};
    g_bridge_depth.depth = depth;
    g_bridge_depth.depthState = D3D12_RESOURCE_STATE_COMMON;
    g_bridge_depth.depthWidth = width;
    g_bridge_depth.depthHeight = height;
    g_bridge_depth.isInvertedDepth = inverted;
    g_bridge_depth.valid = depth != nullptr;
}

// NODIX r138j: the game's frame at its own size, for this frame's Present (DLSS 5 on the game's pixels). The texture is
// the host's: it stays untouched until two Presents later and is left in COMMON; it is copied at the Present.
void SuperMotionSetBridgeColor(ID3D12Resource* color, UINT width, UINT height)
{
    std::lock_guard<std::mutex> lock(g_bridge_depth_mutex);
    g_bridge_color = color;
    g_bridge_color_w = width;
    g_bridge_color_h = height;
}

// The SRV format for a texture's own format (a TYPELESS one read as UNORM).
static DXGI_FORMAT ReadableFormat(DXGI_FORMAT f)
{
    switch (f)
    {
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS: return DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return f;
    }
}

// Copies the host's frame (if one came for this Present) into the engine's own texture, on lfCore.cmd (open, after the
// wait for the game's queue). Returns false when there is none this time.
static bool TakeBridgeColor(ID3D12Device* device)
{
    ID3D12Resource* src = nullptr;
    UINT w = 0, h = 0;
    {
        std::lock_guard<std::mutex> lock(g_bridge_depth_mutex);
        src = g_bridge_color;
        w = g_bridge_color_w;
        h = g_bridge_color_h;
        g_bridge_color = nullptr;
    }
    if (src == nullptr || w < 64 || h < 64)
        return false;

    const D3D12_RESOURCE_DESC sd = src->GetDesc();
    if (sd.Width != w || sd.Height != h || sd.SampleDesc.Count != 1)
        return false;
    if (g_native_copy == nullptr || g_native_copy_w != w || g_native_copy_h != h ||
        g_native_copy->GetDesc().Format != sd.Format)
    {
        if (g_native_copy != nullptr)
        {
            CmdDrain();
            g_native_copy->Release();
            g_native_copy = nullptr;
        }
        D3D12_HEAP_PROPERTIES heap = { D3D12_HEAP_TYPE_DEFAULT };
        D3D12_RESOURCE_DESC td = {};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = w;
        td.Height = h;
        td.DepthOrArraySize = 1;
        td.MipLevels = 1;
        td.Format = sd.Format;
        td.SampleDesc.Count = 1;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &td,
                                                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                                                   IID_PPV_ARGS(&g_native_copy))))
        {
            g_native_copy = nullptr;
            return false;
        }
        g_native_copy_w = w;
        g_native_copy_h = h;
        g_native_copy_format = ReadableFormat(sd.Format);
        Trace("[dlss5] the game's own frame comes from the bridge: %ux%u (format %u)", w, h, (unsigned) sd.Format);
    }

    // (the host's texture is in COMMON: promoted to COPY_SOURCE by the copy itself)
    D3D12_RESOURCE_BARRIER in = Barrier(g_native_copy, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                        D3D12_RESOURCE_STATE_COPY_DEST);
    lfCore.cmd->ResourceBarrier(1, &in);
    lfCore.cmd->CopyResource(g_native_copy, src);
    D3D12_RESOURCE_BARRIER out = Barrier(g_native_copy, D3D12_RESOURCE_STATE_COPY_DEST,
                                         D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    lfCore.cmd->ResourceBarrier(1, &out);
    return true;
}

void SuperMotionSwapChain::SetNativeFrameData(const SuperMotionNativeFrameData& data)
{
    std::lock_guard<std::mutex> lock(_nativeDataMutex);
    _nativeData = data;
}

HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::Present(UINT SyncInterval, UINT Flags)
{
    if (Flags & DXGI_PRESENT_TEST)
        return _real->Present(0, DXGI_PRESENT_TEST);

    SuperMotionFG_Dx12::SyncOptionsFromConfig();

    {
        std::lock_guard<std::mutex> lock(_nativeDataMutex);
        g_opti_frame = _nativeData;
        g_opti_raw_velocity = nullptr;   // (this frame's own: OptiGameVerify sets it again)
        _nativeData.valid = false;
    }
    if (!g_opti_frame.valid)
    {
        // NODIX r136: a DX9 game's own depth, from the bridge (nothing else gives this frame's game data there).
        static bool told = false;
        std::lock_guard<std::mutex> lock(g_bridge_depth_mutex);
        if (g_bridge_depth.valid)
        {
            g_opti_frame = g_bridge_depth;
            g_bridge_depth.valid = false;
            if (!told)
            {
                told = true;
                Trace("[opti] the DX9 game's own depth arrived (%ux%u, %s): DLSS MFG / XeSS MFG use it in place of the "
                      "flat depth", g_opti_frame.depthWidth, g_opti_frame.depthHeight,
                      g_opti_frame.isInvertedDepth ? "inverted" : "standard");
            }
        }
    }

    {
        std::string statusStr;
        const auto fgIn = State::Instance().activeFgInput;
        if (fgIn == FGInput::DLSSG)
            statusStr = "Streamline (DLSS-G)";
        else if (fgIn == FGInput::Upscaler)
            statusStr = "Upscaler (OptiFG)";
        else if (fgIn == FGInput::FSRFG)
            statusStr = "FSR-FG Hook";
        else if (fgIn == FGInput::XeFG)
            statusStr = "XeFG Hook";
        else
            statusStr = "Standalone SwapChain";

        if (g_opti_frame.valid &&
            (g_opti_frame.velocity != nullptr || g_opti_frame.depth != nullptr ||
             g_opti_frame.hudless != nullptr || g_opti_frame.ui != nullptr || g_opti_frame.hasCamera))
        {
            statusStr += " [";
            bool first = true;
            auto appendTag = [&](const char* tag) {
                if (!first)
                    statusStr += " + ";
                statusStr += tag;
                first = false;
            };
            if (g_opti_frame.velocity != nullptr)
                appendTag("MVs");
            if (g_opti_frame.depth != nullptr)
                appendTag("Depth");
            if (g_opti_frame.hudless != nullptr)
                appendTag("HUDless");
            if (g_opti_frame.ui != nullptr)
                appendTag("UI");
            if (g_opti_frame.hasCamera)
                appendTag("Cam3D");
            statusStr += "]";
        }
        else if (fgIn != FGInput::NoFG)
        {
            statusStr += " [Backbuffer]";
        }

        std::lock_guard<std::mutex> lock(g_opti_status_mutex);
        g_opti_native_status = std::move(statusStr);
    }

    const UINT completed = _index;
    _index = (_index + 1) % _gameBufferCount;

    if (_gameWaitable != nullptr)
        ReleaseSemaphore(_gameWaitable, 1, nullptr);

    if (!_engineReady || !EnsureSuperMotionEngine(_width, _height, _gameFormat))
        return _real->Present(SyncInterval, Flags);

    struct Sent { ~Sent() { CmdCarryFlush(); } } sent;
    FgConfigure(static_cast<unsigned>(smOpt.multiplier.load() - 1));

    // Wait on GPU for the game's rendering + ImGui overlay into _buffers[completed]
    const UINT64 fv = ++_gameFenceVal;
    if (FAILED(_gameQueue->Signal(_gameFence, fv)) || FAILED(lfCore.direct_queue->Wait(_gameFence, fv)))
        return _real->Present(SyncInterval, Flags);

    // NODIX r105, Low Latency: the game no longer runs ahead of the card. This Present returns at once (the engine's
    // presenter shows the frames), so nothing held the game back - not DXGI's queue, not the waitable (released at every
    // Present) - and a game that fills the card handed it two and three frames before it drew them: each frame's input
    // read 25 ms and more before its turn on the card, at 40 FPS, on top of the frame interpolation must wait for
    // (engine.log 22:28: every frame 56 - 74 ms after its moment, where the app's own presenter held 34 - 40). Held
    // here until the card has drawn the frame before - one frame on the card while the next is being made, as DXGI
    // with a frame latency of one; with Reflex running in the game it is already so and nothing is waited for.
    {
        static double held = 0.0;
        static unsigned held_frames = 0, frames = 0;
        static ULONGLONG since = 0;
        if (smOpt.low_latency.load() != 0 && fv > 1 && _gameFence->GetCompletedValue() < fv - 1)
        {
            static HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (done != nullptr && SUCCEEDED(_gameFence->SetEventOnCompletion(fv - 1, done)))
            {
                LARGE_INTEGER a {}, b {}, f {};
                QueryPerformanceCounter(&a);
                WaitForSingleObject(done, 100);
                QueryPerformanceCounter(&b);
                QueryPerformanceFrequency(&f);
                held += double(b.QuadPart - a.QuadPart) / double(f.QuadPart);
                ++held_frames;
            }
        }
        ++frames;
        const ULONGLONG tick = GetTickCount64();
        if (since == 0)
            since = tick;
        else if (tick - since >= 2000)
        {
            Trace("[latency] the game held at its Present until the card drew its frame before: %u of %u frames, %.1f ms "
                  "each on average (Low Latency %s)", held_frames, frames, held_frames ? 1000.0 * held / held_frames : 0.0,
                  smOpt.low_latency.load() != 0 ? "on" : "off");
            held = 0.0;
            held_frames = frames = 0;
            since = tick;
        }
    }

    // Copy _buffers[completed] into lfCap.bridge12 at the start of the SuperMotion command list
    if (!CmdOpen())
        return _real->Present(SyncInterval, Flags);

    D3D12_RESOURCE_BARRIER preCopy[2] = {
        Barrier(_buffers[completed], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE),
        Barrier(lfCap.bridge12, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST)
    };
    lfCore.cmd->ResourceBarrier(2, preCopy);
    lfCore.cmd->CopyResource(lfCap.bridge12, _buffers[completed]);
    D3D12_RESOURCE_BARRIER postCopy[2] = {
        Barrier(_buffers[completed], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT),
        Barrier(lfCap.bridge12, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON)
    };
    lfCore.cmd->ResourceBarrier(2, postCopy);
    // NODIX r138j: the game's own frame, when the bridge handed it for this Present (DLSS 5 works on it)
    const bool nativeFrame = TakeBridgeColor(_device);
    CmdCarry();

    LARGE_INTEGER qpc {}, freq {};
    QueryPerformanceCounter(&qpc);
    QueryPerformanceFrequency(&freq);
    lfCap.stamp = double(qpc.QuadPart) / double(freq.QuadPart);
    lfCap.picture_changed = true;

    if (!SwizzleIntoPicture(g_inproc_pipe))
        return S_OK;

    SourceSeen(false);
    FgGateFresh(lfCap.stamp);

    // What OptiScaler hands over from the game this frame (Streamline / the upscaler / FSR-FG / XeFG inputs).
    const bool nativeMVs = g_opti_frame.valid && g_opti_frame.velocity != nullptr;
    if (nativeMVs && !g_fg_native_seen)
    {
        g_fg_native_seen = true;
        Trace("[opti] the game's own motion vectors arrived: DLSS MFG / XeSS MFG make their frames at the picture's size from "
              "them (and its depth, camera and HUDless), no longer rebuilt by the engine's own motion");
    }
    {
        // Said in the engine's log once a second: what came from the game, so a log tells whether the generator
        // works from the game's own motion or from the picture alone.
        static unsigned frames = 0, mvs = 0, depths = 0, resets = 0;
        static ULONGLONG since = 0;
        ++frames;
        mvs += nativeMVs ? 1u : 0u;
        depths += (g_opti_frame.valid && g_opti_frame.depth != nullptr) ? 1u : 0u;
        resets += (g_opti_frame.valid && g_opti_frame.reset) ? 1u : 0u;
        const ULONGLONG tick = GetTickCount64();
        if (since == 0)
            since = tick;
        else if (tick - since >= 1000)
        {
            Trace("[opti] from the game, of %u frames: motion vectors %u, depth %u, resets %u (input: %s)", frames, mvs,
                  depths, resets, State::Instance().activeFgInput == FGInput::DLSSG      ? "Streamline"
                                  : State::Instance().activeFgInput == FGInput::Upscaler ? "upscaler"
                                  : State::Instance().activeFgInput == FGInput::NoFG     ? "none"
                                                                                         : "other");
            frames = mvs = depths = resets = 0;
            since = tick;
        }
    }

    const double changed = LumaChangeNow();
    // With the game's own motion vectors the game says when history breaks (its reset flag): a fast mouse turn
    // changes most of the picture, and judged by brightness alone it was taken for a scene cut - no frames in
    // between at exactly the moments that need them most (FIX PACING 4: "never stop generating"). Brightness
    // still decides when there is nothing from the game (FG Input = None).
    const bool cut = nativeMVs ? false : SceneCutNow(changed, MsmSelected() && LearnTurning());
    const bool restart = cut || (g_inproc_real_count == 0) || (g_opti_frame.valid && g_opti_frame.reset);
    // The fast motion guard is for the engine's own search, which only reaches so far; the game's vectors follow
    // any speed.
    g_fg_too_fast = GuardTooFast(restart) && !nativeMVs;

    if (lfLuma.mapped && lfCap.luma_ok)
        LearnLooked(lfLuma.view, static_cast<int>(lfLuma.w), static_cast<int>(lfLuma.h), lfCap.stamp);
    LearnFrame(lfCap.stamp, restart, g_fg_prior.moved, RebuildPrior::kAcross * RebuildPrior::kDown);
    if (lfLuma.mapped && lfCap.luma_ok)
        LearnSeen(lfLuma.view, static_cast<int>(lfLuma.w), static_cast<int>(lfLuma.h));
    if (lfLuma.mapped && lfCap.luma_ok)
        LightSeen(lfLuma.view, lfLuma.w, lfLuma.h);

    const bool generating = FgRequested();
    // The engine's own motion field (NVIDIA OFA / the network) is only made when the game gave none: with the
    // game's vectors it was made and then thrown away (OptiNativePreparePair writes over it), card time for nothing.
    if (generating && MotionGiven() && !nativeMVs)
    {
        UINT64 upload_done = 0;
        const bool try_nvofa = OfaWanted() && !ofa.failed && lfLuma.mapped;
        const bool nvofa_used = try_nvofa && OfaRun(g_inproc_pipe, restart, &upload_done);
        const bool reset_motion = restart || (try_nvofa && !nvofa_used);
        if (!nvofa_used)
            NetMotionRun(g_inproc_pipe, reset_motion, &upload_done);
    }

    // NODIX: DLSS 5 on the real frame (set up only in the DX9 bridge and SM Tracking games without an upscaler,
    // upscaler 7) - before the frames in between are made, so they carry it too. The DLSS 5 tab is read here, so turning
    // it on or off, or moving its resolution, takes effect at once.
    SyncDlss5ForEngine(Config::Instance());
    // NODIX r138k: an old game's own frame enlarged by the upscaler picked for it (only with the game's frame here)
    g_game_sr_kind = std::clamp(Config::Instance()->SM_GameUpscaler.value_or_default(), 0, 3);
    if (Dlss5Wanted() || (g_game_sr_kind > 0 && nativeFrame && g_native_copy != nullptr))
    {
        // NODIX r137: this frame's depth from the game (in a DX9 game, the bridge's) goes to DLSS 5 too.
        g_dlss5_depth = {};
        if (g_opti_frame.valid && g_opti_frame.depth != nullptr)
        {
            const auto dd = g_opti_frame.depth->GetDesc();
            g_dlss5_depth.tex = g_opti_frame.depth;
            g_dlss5_depth.state = g_opti_frame.depthState;
            g_dlss5_depth.w = g_opti_frame.depthWidth > 0 ? g_opti_frame.depthWidth : static_cast<UINT>(dd.Width);
            g_dlss5_depth.h = g_opti_frame.depthHeight > 0 ? g_opti_frame.depthHeight : dd.Height;
            g_dlss5_depth.inverted = g_opti_frame.isInvertedDepth;
        }
        g_dlss5_native = {};
        if (nativeFrame && g_native_copy != nullptr)
            g_dlss5_native = { g_native_copy, g_native_copy_w, g_native_copy_h, g_native_copy_format };
        Dlss5Run(g_inproc_pipe, restart, false, !generating);
        g_dlss5_depth = {};
        g_dlss5_native = {};
    }
    else if (g_game_sr_kind == 0)
        GameSrDrop(); // (turned off: the upscaler goes; nothing when there was none)

    lfShow.history_restart = restart;

    ++g_inproc_real_count;
    const ULONGLONG nowTick = GetTickCount64();
    if (g_inproc_fps_tick == 0)
        g_inproc_fps_tick = nowTick;
    else if (nowTick - g_inproc_fps_tick >= 1000)
    {
        g_inproc_fps_tick = nowTick;
        int base = -1, shown = -1;
        CounterRates(base, shown);
        if (base >= 0 && shown >= 0)
            Status("@fps %d %d", base, shown);

        const int mfg = smOpt.mfg.load() == 0 ? 0 : (g_fg.failed ? -1 : static_cast<int>(FgExtraFrames()) + 1);
        if (mfg > 0)
            Status("@mfg %d", mfg);
        else if (mfg == 0)
            Status("@mfg off");

        LearnTell();
    }

    ShowPassThrough(g_inproc_pipe);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::Present1(UINT SyncInterval, UINT PresentFlags,
                                                         const DXGI_PRESENT_PARAMETERS* pPresentParameters)
{
    return Present(SyncInterval, PresentFlags);
}

HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::GetBuffer(UINT Buffer, REFIID riid, void** ppSurface)
{
    if (ppSurface == nullptr || Buffer >= _gameBufferCount || _buffers[Buffer] == nullptr)
        return DXGI_ERROR_INVALID_CALL;
    return _buffers[Buffer]->QueryInterface(riid, ppSurface);
}

UINT STDMETHODCALLTYPE SuperMotionSwapChain::GetCurrentBackBufferIndex() { return _index; }

HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::ResizeBuffers(UINT BufferCount, UINT Width, UINT Height,
                                                              DXGI_FORMAT NewFormat, UINT SwapChainFlags)
{
    DrainAllQueues();
    CloseFgResources();
    CmdDrain();
    ReleaseGameBuffers();

    if (BufferCount != 0)
        _gameBufferCount = std::clamp(BufferCount, 2u, kMaxBuffers);
    if (NewFormat != DXGI_FORMAT_UNKNOWN)
        _gameFormat = NewFormat;
    _gameFlags = SwapChainFlags;

    if (Width == 0 || Height == 0)
    {
        RECT r {};
        if (_hwnd != nullptr && GetClientRect(_hwnd, &r))
        {
            if (Width == 0)
                Width = r.right - r.left;
            if (Height == 0)
                Height = r.bottom - r.top;
        }
    }

    DXGI_SWAP_CHAIN_DESC1 curRealDesc {};
    const bool gotCurDesc = SUCCEEDED(_real->GetDesc1(&curRealDesc));
    const UINT realTearing = gotCurDesc ? (curRealDesc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) : 0u;
    const DXGI_FORMAT realFormat =
        (gotCurDesc && curRealDesc.Format != DXGI_FORMAT_UNKNOWN) ? curRealDesc.Format : DXGI_FORMAT_R8G8B8A8_UNORM;
    const UINT realFlags =
        (SwapChainFlags & ~(DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT | DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING)) |
        realTearing | (_realWaitable != nullptr ? DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT : 0u);

    HRESULT hr = _real->ResizeBuffers(0, Width, Height, realFormat, realFlags);
    if (FAILED(hr) && gotCurDesc)
        hr = _real->ResizeBuffers(0, Width, Height, realFormat, curRealDesc.Flags);
    if (FAILED(hr))
        return hr;

    DXGI_SWAP_CHAIN_DESC1 realDesc {};
    if (_real->GetDesc1(&realDesc) == S_OK)
    {
        _width = realDesc.Width;
        _height = realDesc.Height;
    }
    else
    {
        _width = Width;
        _height = Height;
    }

    if (!CreateGameBuffers(_gameBufferCount, _width, _height, _gameFormat))
        return E_FAIL;

    g_inproc_w = 0;
    g_inproc_h = 0;
    _engineReady = EnsureSuperMotionEngine(_width, _height, _gameFormat);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::ResizeBuffers1(UINT BufferCount, UINT Width, UINT Height,
                                                               DXGI_FORMAT Format, UINT SwapChainFlags,
                                                               const UINT* pCreationNodeMask,
                                                               IUnknown* const* ppPresentQueue)
{
    return ResizeBuffers(BufferCount, Width, Height, Format, SwapChainFlags);
}

HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::GetDesc(DXGI_SWAP_CHAIN_DESC* pDesc)
{
    if (pDesc == nullptr)
        return E_INVALIDARG;
    HRESULT hr = _real->GetDesc(pDesc);
    if (SUCCEEDED(hr))
    {
        pDesc->BufferCount = _gameBufferCount;
        pDesc->BufferDesc.Format = _gameFormat;
        pDesc->Flags = _gameFlags;
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::GetDesc1(DXGI_SWAP_CHAIN_DESC1* pDesc)
{
    if (pDesc == nullptr)
        return E_INVALIDARG;
    HRESULT hr = _real->GetDesc1(pDesc);
    if (SUCCEEDED(hr))
    {
        pDesc->BufferCount = _gameBufferCount;
        pDesc->Format = _gameFormat;
        pDesc->Flags = _gameFlags;
    }
    return hr;
}

HANDLE STDMETHODCALLTYPE SuperMotionSwapChain::GetFrameLatencyWaitableObject()
{
    if (_gameWaitable == nullptr)
        return nullptr;
    HANDLE dup = nullptr;
    DuplicateHandle(GetCurrentProcess(), _gameWaitable, GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_SAME_ACCESS);
    return dup;
}

HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::SetMaximumFrameLatency(UINT MaxLatency)
{
    if (_real3 == nullptr || _realWaitable == nullptr)
        return DXGI_ERROR_UNSUPPORTED;
    return _real3->SetMaximumFrameLatency(MaxLatency);
}

HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::GetMaximumFrameLatency(UINT* pMaxLatency)
{
    if (_real3 == nullptr || _realWaitable == nullptr)
        return DXGI_ERROR_UNSUPPORTED;
    return _real3->GetMaximumFrameLatency(pMaxLatency);
}

HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::QueryInterface(REFIID riid, void** ppvObject)
{
    if (ppvObject == nullptr)
        return E_POINTER;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) || riid == __uuidof(IDXGIDeviceSubObject) ||
        riid == __uuidof(IDXGISwapChain) || riid == __uuidof(IDXGISwapChain1) || riid == __uuidof(IDXGISwapChain2) ||
        riid == __uuidof(IDXGISwapChain3) || riid == __uuidof(IDXGISwapChain4))
    {
        *ppvObject = static_cast<IDXGISwapChain4*>(this);
        AddRef();
        return S_OK;
    }

    return _real->QueryInterface(riid, ppvObject);
}

ULONG STDMETHODCALLTYPE SuperMotionSwapChain::AddRef() { return InterlockedIncrement(&_refCount); }

ULONG STDMETHODCALLTYPE SuperMotionSwapChain::Release()
{
    ULONG ref = InterlockedDecrement(&_refCount);
    if (ref == 0)
        delete this;
    return ref;
}

HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::SetPrivateData(REFGUID Name, UINT DataSize, const void* pData)
{
    return _real->SetPrivateData(Name, DataSize, pData);
}
HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::SetPrivateDataInterface(REFGUID Name, const IUnknown* pUnknown)
{
    return _real->SetPrivateDataInterface(Name, pUnknown);
}
HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::GetPrivateData(REFGUID Name, UINT* pDataSize, void* pData)
{
    return _real->GetPrivateData(Name, pDataSize, pData);
}
HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::GetParent(REFIID riid, void** ppParent)
{
    return _real->GetParent(riid, ppParent);
}
HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::GetDevice(REFIID riid, void** ppDevice)
{
    if (ppDevice == nullptr)
        return E_INVALIDARG;
    if (SUCCEEDED(_gameQueue->QueryInterface(riid, ppDevice)))
        return S_OK;
    if (SUCCEEDED(_device->QueryInterface(riid, ppDevice)))
        return S_OK;
    return _real->GetDevice(riid, ppDevice);
}
HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::SetFullscreenState(BOOL Fullscreen, IDXGIOutput* pTarget)
{
    return _real->SetFullscreenState(Fullscreen, pTarget);
}
HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::GetFullscreenState(BOOL* pFullscreen, IDXGIOutput** ppTarget)
{
    return _real->GetFullscreenState(pFullscreen, ppTarget);
}
HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::ResizeTarget(const DXGI_MODE_DESC* pNewTargetParameters)
{
    return _real->ResizeTarget(pNewTargetParameters);
}
HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::GetContainingOutput(IDXGIOutput** ppOutput)
{
    return _real->GetContainingOutput(ppOutput);
}
HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::GetFrameStatistics(DXGI_FRAME_STATISTICS* pStats)
{
    return _real->GetFrameStatistics(pStats);
}
HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::GetLastPresentCount(UINT* pLastPresentCount)
{
    return _real->GetLastPresentCount(pLastPresentCount);
}
HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pDesc)
{
    return _real->GetFullscreenDesc(pDesc);
}
HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::GetHwnd(HWND* pHwnd) { return _real->GetHwnd(pHwnd); }
HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::GetCoreWindow(REFIID refiid, void** ppUnk)
{
    return _real->GetCoreWindow(refiid, ppUnk);
}
BOOL STDMETHODCALLTYPE SuperMotionSwapChain::IsTemporaryMonoSupported() { return _real->IsTemporaryMonoSupported(); }
HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::GetRestrictToOutput(IDXGIOutput** ppRestrictToOutput)
{
    return _real->GetRestrictToOutput(ppRestrictToOutput);
}
HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::SetBackgroundColor(const DXGI_RGBA* pColor)
{
    return _real->SetBackgroundColor(pColor);
}
HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::GetBackgroundColor(DXGI_RGBA* pColor)
{
    return _real->GetBackgroundColor(pColor);
}
HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::SetRotation(DXGI_MODE_ROTATION Rotation)
{
    return _real->SetRotation(Rotation);
}
HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::GetRotation(DXGI_MODE_ROTATION* pRotation)
{
    return _real->GetRotation(pRotation);
}
HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::SetSourceSize(UINT Width, UINT Height)
{
    return _real3 ? _real3->SetSourceSize(Width, Height) : E_NOINTERFACE;
}
HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::GetSourceSize(UINT* pWidth, UINT* pHeight)
{
    return _real3 ? _real3->GetSourceSize(pWidth, pHeight) : E_NOINTERFACE;
}
HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::SetMatrixTransform(const DXGI_MATRIX_3X2_F* pMatrix)
{
    return _real3 ? _real3->SetMatrixTransform(pMatrix) : E_NOINTERFACE;
}
HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::GetMatrixTransform(DXGI_MATRIX_3X2_F* pMatrix)
{
    return _real3 ? _real3->GetMatrixTransform(pMatrix) : E_NOINTERFACE;
}
HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE ColorSpace,
                                                                       UINT* pColorSpaceSupport)
{
    return _real3 ? _real3->CheckColorSpaceSupport(ColorSpace, pColorSpaceSupport) : E_NOINTERFACE;
}
HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::SetColorSpace1(DXGI_COLOR_SPACE_TYPE ColorSpace)
{
    return _real3 ? _real3->SetColorSpace1(ColorSpace) : E_NOINTERFACE;
}
HRESULT STDMETHODCALLTYPE SuperMotionSwapChain::SetHDRMetaData(DXGI_HDR_METADATA_TYPE Type, UINT Size, void* pMetaData)
{
    IDXGISwapChain4* sc4 = nullptr;
    if (FAILED(_real->QueryInterface(IID_PPV_ARGS(&sc4))))
        return E_NOINTERFACE;
    HRESULT hr = sc4->SetHDRMetaData(Type, Size, pMetaData);
    sc4->Release();
    return hr;
}
