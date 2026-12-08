#include "pch.h"
#include "SuperMotionGameSR.h"

#include <Config.h>
#include <State.h>
#include <NVNGX_Parameter.h>
#include <misc/IdentifyGpu.h>
#include <upscalers/IFeature_Dx12.h>
#include <upscalers/dlss/DLSSFeature_Dx12.h>
#include <upscalers/ffx/FFXFeature_Dx12.h>
#include <upscalers/xess/XeSSFeature_Dx12.h>

#include <memory>

// NODIX r138k - see SuperMotionGameSR.h. One upscaler at a time, made for the sizes it is given; no jitter (an old
// game does not move its picture by a sub-pixel each frame), the engine's own motion field, depth when the game gave
// one. What the upscaler leaves is the picture the engine generates frames from.
namespace
{
// (never destroyed when the process ends: an upscaler's end then would call into a runtime whose threads are gone)
std::unique_ptr<IFeature_Dx12>& g_feature = *new std::unique_ptr<IFeature_Dx12>();
NVSDK_NGX_Parameter* g_params = nullptr;
SuperMotionGameSrKind g_kind = SuperMotionGameSrKind::Off;
unsigned g_in_w = 0, g_in_h = 0, g_out_w = 0, g_out_h = 0;
bool g_inverted = true;
bool g_refused[4] = {};
unsigned g_handle = 0x5E5E0000;
bool g_told = false;

// NODIX r138l: a fixed exposure of 1 (a 1x1 R32_FLOAT texture, NPSR once filled) in place of the upscalers' auto
// exposure. The game's picture is already the finished LDR image: auto exposure on a dark one (Hitman's menus) lifted
// single dark pixels at edges into bright specks with XeSS. Never released (two tiny objects; the upload must outlive
// the copy that reads it).
ID3D12Resource* g_exposure = nullptr;
ID3D12Resource* g_exposure_upload = nullptr;
ID3D12Device* g_exposure_device = nullptr;

ID3D12Resource* Exposure(ID3D12Device* device, ID3D12GraphicsCommandList* list)
{
    if (g_exposure != nullptr && g_exposure_device == device)
        return g_exposure;
    g_exposure = nullptr; // (another device: the old pair stays, unused)
    g_exposure_upload = nullptr;
    g_exposure_device = device;

    D3D12_HEAP_PROPERTIES def = { D3D12_HEAP_TYPE_DEFAULT };
    D3D12_RESOURCE_DESC td = {};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = 1;
    td.Height = 1;
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R32_FLOAT;
    td.SampleDesc.Count = 1;
    ID3D12Resource* tex = nullptr;
    if (FAILED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&tex))))
        return nullptr;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
    UINT64 total = 0;
    device->GetCopyableFootprints(&td, 0, 1, 0, &fp, nullptr, nullptr, &total);
    D3D12_HEAP_PROPERTIES up = { D3D12_HEAP_TYPE_UPLOAD };
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = total;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* upload = nullptr;
    if (FAILED(device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                               IID_PPV_ARGS(&upload))))
    {
        tex->Release();
        return nullptr;
    }
    float* p = nullptr;
    if (FAILED(upload->Map(0, nullptr, reinterpret_cast<void**>(&p))) || p == nullptr)
    {
        upload->Release();
        tex->Release();
        return nullptr;
    }
    p[0] = 1.0f;
    upload->Unmap(0, nullptr);
    D3D12_TEXTURE_COPY_LOCATION src = {}, dst = {};
    src.pResource = upload;
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint = fp;
    dst.pResource = tex;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = tex;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    list->ResourceBarrier(1, &b);
    g_exposure = tex;
    g_exposure_upload = upload;
    return g_exposure;
}

NVSDK_NGX_PerfQuality_Value QualityFor(unsigned in_h, unsigned out_h)
{
    const double ratio = in_h > 0 ? double(out_h) / double(in_h) : 1.0;
    if (ratio > 2.1)
        return NVSDK_NGX_PerfQuality_Value_UltraPerformance;
    if (ratio > 1.75)
        return NVSDK_NGX_PerfQuality_Value_MaxPerf;
    if (ratio > 1.6)
        return NVSDK_NGX_PerfQuality_Value_Balanced;
    if (ratio > 1.01)
        return NVSDK_NGX_PerfQuality_Value_MaxQuality;
    return NVSDK_NGX_PerfQuality_Value_DLAA;
}

bool Make(SuperMotionGameSrKind kind, const SuperMotionGameSrInputs& in)
{
    SuperMotionGameSrRelease();

    g_params = GetNGXParameters(API::DX12, true);
    if (g_params == nullptr)
        return false;
    g_params->Set(NVSDK_NGX_Parameter_Width, in.in_w);
    g_params->Set(NVSDK_NGX_Parameter_Height, in.in_h);
    g_params->Set(NVSDK_NGX_Parameter_OutWidth, in.out_w);
    g_params->Set(NVSDK_NGX_Parameter_OutHeight, in.out_h);
    g_params->Set(NVSDK_NGX_Parameter_PerfQualityValue, static_cast<int>(QualityFor(in.in_h, in.out_h)));
    // (no AutoExposure: a fixed exposure of 1 comes with each frame - see Exposure)
    int flags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
    if (in.depth_inverted)
        flags |= NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
    g_params->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, flags);
    g_params->Set(NVSDK_NGX_Parameter_CreationNodeMask, 1u);
    g_params->Set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);

    const unsigned handle = ++g_handle;
    switch (kind)
    {
    case SuperMotionGameSrKind::DLSS:
        if (!State::Instance().NVNGX_DLSS_Path.has_value())
        {
            LOG_WARN("[SuperMotion] game upscaler: DLSS - nvngx_dlss.dll was not found beside the game or OptiScaler");
            return false;
        }
        if (!IdentifyGpu::getPrimaryGpu().dlssCapable)
        {
            LOG_WARN("[SuperMotion] game upscaler: DLSS - this card cannot run DLSS (an RTX card is needed)");
            return false;
        }
        g_feature = std::make_unique<DLSSFeatureDx12>(handle, g_params);
        break;
    case SuperMotionGameSrKind::FSR:
        g_feature = std::make_unique<FFXFeatureDx12>(handle, g_params);
        break;
    case SuperMotionGameSrKind::XeSS:
        g_feature = std::make_unique<XeSSFeatureDx12>(handle, g_params);
        break;
    default:
        return false;
    }

    if (!g_feature->ModuleLoaded())
    {
        LOG_WARN("[SuperMotion] game upscaler: {} could not be loaded", SuperMotionGameSrName(kind));
        g_feature.reset();
        return false;
    }
    if (!g_feature->Init(in.device, in.list, g_params))
    {
        LOG_WARN("[SuperMotion] game upscaler: {} refused {}x{} -> {}x{}", SuperMotionGameSrName(kind), in.in_w, in.in_h,
                 in.out_w, in.out_h);
        g_feature.reset();
        return false;
    }

    g_kind = kind;
    g_in_w = in.in_w;
    g_in_h = in.in_h;
    g_out_w = in.out_w;
    g_out_h = in.out_h;
    g_inverted = in.depth_inverted;
    LOG_INFO("[SuperMotion] game upscaler: {} ({}) {}x{} -> {}x{}", SuperMotionGameSrName(kind), g_feature->Name(),
             in.in_w, in.in_h, in.out_w, in.out_h);
    return true;
}
} // namespace

const char* SuperMotionGameSrName(SuperMotionGameSrKind kind)
{
    switch (kind)
    {
    case SuperMotionGameSrKind::DLSS:
        return "DLSS";
    case SuperMotionGameSrKind::FSR:
        return "FSR";
    case SuperMotionGameSrKind::XeSS:
        return "XeSS";
    default:
        return "the host's stretch";
    }
}

SuperMotionGameSrKind SuperMotionGameSrActive() { return g_feature ? g_kind : SuperMotionGameSrKind::Off; }

void SuperMotionGameSrRelease()
{
    g_feature.reset();
    if (g_params != nullptr)
    {
        delete static_cast<NVNGX_Parameters*>(g_params);
        g_params = nullptr;
    }
    g_kind = SuperMotionGameSrKind::Off;
    g_in_w = g_in_h = g_out_w = g_out_h = 0;
}

bool SuperMotionGameSrRecord(SuperMotionGameSrKind kind, const SuperMotionGameSrInputs& in)
{
    const int k = static_cast<int>(kind);
    if (k <= 0 || k > 3 || in.device == nullptr || in.list == nullptr || in.color == nullptr || in.motion == nullptr ||
        in.depth == nullptr || in.output == nullptr || in.in_w < 32 || in.in_h < 32 || in.out_w < in.in_w ||
        in.out_h < in.in_h)
        return false;

    // A kind that failed is not tried again each frame; picking another (or Off) clears it.
    for (int i = 1; i <= 3; ++i)
        if (i != k)
            g_refused[i] = false;
    if (g_refused[k])
        return false;

    if (!g_feature || g_kind != kind || g_in_w != in.in_w || g_in_h != in.in_h || g_out_w != in.out_w ||
        g_out_h != in.out_h || g_inverted != in.depth_inverted)
    {
        if (!Make(kind, in))
        {
            g_refused[k] = true;
            SuperMotionGameSrRelease();
            return false;
        }
    }

    NVSDK_NGX_Parameter* p = g_params;
    p->Set(NVSDK_NGX_Parameter_Color, in.color);
    p->Set(NVSDK_NGX_Parameter_Output, in.output);
    p->Set(NVSDK_NGX_Parameter_Depth, in.depth);
    p->Set(NVSDK_NGX_Parameter_MotionVectors, in.motion);
    p->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, 0.0f);
    p->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, 0.0f);
    p->Set(NVSDK_NGX_Parameter_MV_Scale_X, in.motion_scale);
    p->Set(NVSDK_NGX_Parameter_MV_Scale_Y, in.motion_scale);
    p->Set(NVSDK_NGX_Parameter_Reset, in.reset ? 1 : 0);
    p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, in.in_w);
    p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, in.in_h);
    p->Set(NVSDK_NGX_Parameter_Sharpness, 0.0f);
    p->Set(NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, in.frame_ms);
    if (ID3D12Resource* exposure = Exposure(in.device, in.list))
        p->Set(NVSDK_NGX_Parameter_ExposureTexture, exposure);
    p->Set(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, 1.0f);
    p->Set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, 1.0f);

    if (!g_feature->EvaluateDirect(in.list, p))
    {
        LOG_WARN("[SuperMotion] game upscaler: {} failed to run - the host's stretch is shown", SuperMotionGameSrName(kind));
        g_refused[k] = true;
        return false;
    }
    if (!g_told)
    {
        g_told = true;
        LOG_INFO("[SuperMotion] game upscaler: first frame by {}", SuperMotionGameSrName(kind));
    }
    return true;
}
