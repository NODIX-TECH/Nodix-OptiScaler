#pragma once

#include <framegen/IFGFeature_Dx12.h>
#include "SuperMotionSwapChain.h"
#include <string>

class SuperMotionFG_Dx12 : public virtual IFGFeature_Dx12
{
  private:
    SuperMotionSwapChain* _proxy = nullptr;
    ID3D12CommandQueue* _computeQueue = nullptr;
    ID3D12CommandQueue* _presentQueue = nullptr;

    float _prevCameraFwd[3] = { 0.0f, 0.0f, 1.0f };
    bool _hasPrevCameraFwd = false;

    // The game's inputs taken at its Present (TakeAtPresent): Streamline tags them "valid until Present", so OptiScaler
    // keeps no copy and hands over the game's own textures - read by the engine on its queue after the Present, the
    // game had already cleared them for its next frame: motion vectors of nothing but zeros ([mv-check]).
    static constexpr int kTakeRing = 8;
    static constexpr int kTakeTypes = 4;   // motion vectors, depth, HUDless, UI
    ID3D12CommandAllocator* _takeAlloc[kTakeRing] = {};
    ID3D12GraphicsCommandList* _takeList = nullptr;
    ID3D12Fence* _takeFence = nullptr;
    HANDLE _takeEvent = nullptr;
    UINT64 _takeValue = 0;
    UINT64 _takeDone[kTakeRing] = {};
    ID3D12Resource* _taken[kTakeRing][kTakeTypes] = {};
    UINT _takeTurn = 0;
    int _lastDepthSlot = -1;
    int _lastVelSlot = -1;     // r109: the same for the motion vectors   // the ring slot the frame before's depth was taken into (-1: none)

    ID3D12Resource* TakeAtPresent(ID3D12GraphicsCommandList* list, int slot, int what, ID3D12Resource* source,
                                  D3D12_RESOURCE_STATES state, bool depth);
    // Depth of any format (D32, D32S8, D24S8, D16) read by a small shader into R32_FLOAT: CopyResource only goes
    // between formats of one family, and a depth with stencil was not taken at all - the engine read the game's own,
    // cleared for its next frame (a car drawn twice: nothing told it from the road behind).
    ID3D12RootSignature* _depthRoot = nullptr;
    ID3D12PipelineState* _depthPso = nullptr;
    ID3D12DescriptorHeap* _depthHeap = nullptr;
    bool _depthFailed = false;
    ID3D12Resource* TakeDepth(ID3D12GraphicsCommandList* list, int slot, ID3D12Resource* source, D3D12_RESOURCE_STATES state,
                              UINT width, UINT height);
    void ReleaseTaken();

    bool CreateQueues(ID3D12Device* device);
    void ReleaseQueues();

  protected:
    void ReleaseObjects() override final;
    void CreateObjects(ID3D12Device* InDevice) override final;

  public:
    const char* Name() override final { return "Super Motion (NODIX MFG)"; }
    feature_version Version() override final { return { 1, 3, 0 }; }
    HWND Hwnd() override final { return _hwnd; }

    bool CreateSwapchainInternal(IDXGIFactory* factory, ID3D12CommandQueue* cmdQueue, DXGI_SWAP_CHAIN_DESC* desc,
                                 IDXGISwapChain** swapChain) override final;
    bool CreateSwapchain1Internal(IDXGIFactory* factory, ID3D12CommandQueue* cmdQueue, HWND hwnd,
                                  DXGI_SWAP_CHAIN_DESC1* desc, DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc,
                                  IDXGISwapChain1** swapChain) override final;

    bool ReleaseSwapchain(HWND hwnd) override final;

    void CreateContext(ID3D12Device* device, FG_Constants& fgConstants) override final;
    void Activate() override final;
    void Deactivate() override final;
    void DestroyFGContext() override final;
    bool Shutdown() override final;

    void EvaluateState(ID3D12Device* device, FG_Constants& fgConstants) override final;

    bool Present() override final;

    bool SetResource(Dx12Resource* inputResource) override final;
    void SetCommandQueue(FG_ResourceType type, ID3D12CommandQueue* queue) override final;

    void* FrameGenerationContext() override final { return (void*) this; }
    void* SwapchainContext() override final { return _proxy; }

    bool SetInterpolatedFrameCount(UINT interpolatedFrameCount) override final
    {
        _framesToInterpolate = std::clamp(interpolatedFrameCount, 1u, 5u);
        return true;
    }

    // Live telemetry & controls for the NODIX Super Motion UI
    static void SyncOptionsFromConfig();
    static void GetLiveStatus(int& outBaseFps, int& outShownFps, std::string& outEngineName,
                              std::string& outMfgState, std::string& outAmlState, std::string& outVrrState,
                              std::string* outNativeInputs = nullptr);
    static void ResetCurrentGameAml();

    SuperMotionFG_Dx12();
    ~SuperMotionFG_Dx12() override;
};
