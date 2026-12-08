#pragma once

#include <d3d9.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <mutex>
#include <vector>

#include <framegen/IFGFeature_Dx12.h>
#include <with_dx12/dx9_depth.h>

class Dx9wDx12Bridge
{
  public:
    Dx9wDx12Bridge() = default;
    ~Dx9wDx12Bridge();

    bool Init(IDirect3DDevice9* d3d9Device, HWND gameHwnd, HWND hiddenHwnd, UINT width, UINT height,
              UINT presentationInterval, bool wasFullscreen);
    void Shutdown();

    bool OnPresent(IDirect3DDevice9* d3d9Device);
    void OnBeforeReset();
    bool OnAfterReset(IDirect3DDevice9* d3d9Device, UINT newWidth, UINT newHeight, UINT presentationInterval);

    HWND GameHwnd() const { return _gameHwnd; }
    HWND HiddenHwnd() const { return _hiddenHwnd; }
    IDirect3DDevice9* D3D9Device() const { return _d3d9Device; }
    IDXGISwapChain4* FGSwapChain() const { return _fgSwapChain; }
    bool IsReady() const { return _fgSwapChain != nullptr && _dx12Device != nullptr && _dx12Queue != nullptr; }
    Dx9DepthCapture& Depth() { return _depth; } // NODIX r136: the game's depth (dx9_depth.h)

  private:
    static constexpr UINT kUploadSlots = 3;

    bool CreateFGSwapChain(UINT width, UINT height);
    bool InitTransferResources(IDirect3DDevice9* d3d9Device, UINT width, UINT height);
    bool TryInitSharedGpuPath(IDirect3DDevice9* d3d9Device, UINT width, UINT height);
    bool InitUploadRingPath(IDirect3DDevice9* d3d9Device, UINT width, UINT height);
    void ReleaseD3D9TransferResources();
    void ReleaseAllTransferResources();
    void ShutdownLocked();

    bool CopyViaSharedGpu(IDirect3DDevice9* d3d9Device, IDirect3DSurface9* backBuffer);
    bool CopyViaUploadRing(IDirect3DDevice9* d3d9Device, IDirect3DSurface9* backBuffer);

    // NODIX r136: the game's depth read back into the slot's upload buffer and copied into its own texture, in the
    // list that carries the picture. True when it was (and Super Motion is told).
    bool RecordDepth(ID3D12GraphicsCommandList* list, UINT slot);
    bool RecordDepthCopy(ID3D12GraphicsCommandList* list, UINT slot); // (rows already in the slot's buffer)
    bool EnsureDepthRing(UINT width, UINT height);
    void ReleaseDepthRing(bool now);

    bool WaitForDx12FenceValue(UINT64 value);
    bool WaitForDx12CopyIdle();
    void WaitForFgPresentQueue();

    IDirect3DDevice9* _d3d9Device = nullptr;
    bool _isD3D9Ex = false;
    HWND _gameHwnd = nullptr;
    HWND _hiddenHwnd = nullptr;
    UINT _width = 0;
    UINT _height = 0;
    UINT _presentationInterval = 0;
    bool _wasFullscreen = false;

    ID3D12Device* _dx12Device = nullptr;
    ID3D12CommandQueue* _dx12Queue = nullptr;
    IDXGISwapChain4* _fgSwapChain = nullptr;
    IFGFeature_Dx12* _fg = nullptr;
    bool _fgSwapChainIsRealFG = false;
    bool _tearingSupported = false;

    // Tier 1: GPU-to-GPU shared path (D3D9Ex shared RT -> D3D11 -> NT shared -> D3D12)
    bool _useSharedGpuPath = false;
    IDirect3DTexture9* _sharedDx9Tex = nullptr;
    IDirect3DSurface9* _sharedDx9Surf = nullptr;
    HANDLE _sharedDx9Handle = nullptr;
    IDirect3DQuery9* _d3d9EventQuery = nullptr;
    ID3D11Device* _dx11Device = nullptr;
    ID3D11Device5* _dx11Device5 = nullptr;
    ID3D11DeviceContext* _dx11Context = nullptr;
    ID3D11DeviceContext4* _dx11Context4 = nullptr;
    ID3D11Texture2D* _openedDx11FromDx9 = nullptr;
    ID3D11Texture2D* _ntSharedDx11Tex = nullptr;
    HANDLE _ntSharedTexHandle = nullptr;
    ID3D12Resource* _openedDx12SharedTex = nullptr;
    ID3D11Fence* _dx11Fence = nullptr;
    ID3D12Fence* _dx12SharedFence = nullptr;
    HANDLE _sharedFenceHandle = nullptr;
    UINT64 _sharedFenceValue = 1;

    // Tier 2: Universal fallback path (GetRenderTargetData -> persistently mapped DX12 upload ring)
    D3DFORMAT _transferFormat = D3DFMT_A8R8G8B8;
    IDirect3DSurface9* _stagingRtSurface = nullptr;
    IDirect3DSurface9* _sysMemSurface = nullptr;
    ID3D12Resource* _uploadBuffers[kUploadSlots] = {};
    void* _mappedUpload[kUploadSlots] = {};
    UINT64 _slotFenceValues[kUploadSlots] = {};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT _uploadFootprint {};
    UINT64 _uploadBufferSize = 0;
    UINT _rowSizeInBytes = 0;
    UINT _numRows = 0;

    // Shared DX12 copy command list & fence
    ID3D12CommandAllocator* _copyAllocators[kUploadSlots] = {};
    ID3D12GraphicsCommandList* _copyLists[kUploadSlots] = {};
    ID3D12Fence* _copyFence = nullptr;
    HANDLE _copyFenceEvent = nullptr;
    UINT64 _copyFenceValue = 0;
    UINT _slot = 0;
    double _lastFrameTimeMs = -1.0;

    // NODIX r136: the game's depth (R32F, half the picture), one per slot as the picture's upload buffers.
    Dx9DepthCapture _depth;
    bool _depthFresh = false;
    ID3D12Resource* _depthUpload[kUploadSlots] = {};
    void* _depthMapped[kUploadSlots] = {};
    ID3D12Resource* _depthTex[kUploadSlots] = {};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT _depthFootprint {};
    UINT _depthW = 0, _depthH = 0;
    // (Textures Super Motion may still read: let go of a few frames later, not at once.)
    std::vector<std::pair<ID3D12Resource*, UINT64>> _depthRetired;
    UINT64 _presents = 0;

    std::mutex _mutex;
};
