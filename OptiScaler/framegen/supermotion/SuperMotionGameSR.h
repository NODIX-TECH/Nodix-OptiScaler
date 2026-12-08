#pragma once
// NODIX r138k: an old game's own frame enlarged to the screen by one of OptiScaler's upscalers (DLSS / FSR / XeSS),
// for Super Motion's DX9 / DX10 / DX11 bridge games (the host hands the engine the game's frame at its own size). Kept
// in its own file: OptiScaler's upscaler headers stay apart from the engine's own NGX headers.
#include <d3d12.h>

enum class SuperMotionGameSrKind : int
{
    Off = 0,  // the host's plain stretch, as before
    DLSS = 1, // NVIDIA DLSS (nvngx_dlss.dll beside the game or OptiScaler; RTX)
    FSR = 2,  // AMD FidelityFX (FSR 3.1, FSR 4 where the card has it)
    XeSS = 3, // Intel XeSS
};

struct SuperMotionGameSrInputs
{
    ID3D12Device* device = nullptr;
    ID3D12GraphicsCommandList* list = nullptr; // open, direct
    ID3D12Resource* color = nullptr;            // in_w x in_h, NON_PIXEL_SHADER_RESOURCE
    ID3D12Resource* motion = nullptr;           // in_w x in_h, R16G16_FLOAT, pixels, NON_PIXEL_SHADER_RESOURCE
    ID3D12Resource* depth = nullptr;            // in_w x in_h, R32_FLOAT, NON_PIXEL_SHADER_RESOURCE
    ID3D12Resource* output = nullptr;           // out_w x out_h, RGBA8 UNORM, UNORDERED_ACCESS
    unsigned in_w = 0, in_h = 0, out_w = 0, out_h = 0;
    bool depth_inverted = true;
    bool reset = false;
    float frame_ms = 16.7f;
    float motion_scale = 1.0f; // (multiplies the motion field's pixels; -1 turns its direction)
};

// Records the upscaler's work on inputs.list. Makes the upscaler when the kind or the sizes change (waiting for the
// card is the caller's: call SuperMotionGameSrRelease first when the old one may still be in use). False when it could
// not (the reason is in OptiScaler.log once; the kind is then not tried again until another is picked).
bool SuperMotionGameSrRecord(SuperMotionGameSrKind kind, const SuperMotionGameSrInputs& inputs);

// The upscaler in use (or none), and the name shown for it.
SuperMotionGameSrKind SuperMotionGameSrActive();
const char* SuperMotionGameSrName(SuperMotionGameSrKind kind);

// Drops the upscaler (the caller has waited for the card).
void SuperMotionGameSrRelease();
