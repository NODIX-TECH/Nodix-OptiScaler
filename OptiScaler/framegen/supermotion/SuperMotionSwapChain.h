#pragma once

#include <SysUtils.h>
#include <dxgi1_6.h>
#include <d3d12.h>
#include <mutex>

struct SuperMotionNativeFrameData
{
    ID3D12Resource* velocity = nullptr;
    D3D12_RESOURCE_STATES velocityState = D3D12_RESOURCE_STATE_COMMON;
    UINT velocityWidth = 0;
    UINT velocityHeight = 0;
    float mvScaleX = 1.0f;
    float mvScaleY = 1.0f;
    bool isLowResMV = false;
    bool isJitteredMV = false;

    ID3D12Resource* depth = nullptr;
    D3D12_RESOURCE_STATES depthState = D3D12_RESOURCE_STATE_COMMON;
    UINT depthWidth = 0;
    UINT depthHeight = 0;
    bool isInvertedDepth = false;
    ID3D12Resource* depthBefore = nullptr;
    // r109: the frame before's own motion vectors, taken at its Present (as the game gave them, readable) - how what
    // only the frame before shows (uncovered behind a car, leaving the screen) moves on.
    ID3D12Resource* velocityBefore = nullptr;   // the frame before's depth, taken at its Present (R32_FLOAT, readable)
    bool isInfiniteDepth = false;

    ID3D12Resource* hudless = nullptr;
    D3D12_RESOURCE_STATES hudlessState = D3D12_RESOURCE_STATE_COMMON;
    UINT hudlessWidth = 0;
    UINT hudlessHeight = 0;

    ID3D12Resource* ui = nullptr;
    D3D12_RESOURCE_STATES uiState = D3D12_RESOURCE_STATE_COMMON;
    UINT uiWidth = 0;
    UINT uiHeight = 0;

    float jitterX = 0.0f;
    float jitterY = 0.0f;
    float cameraNear = 0.1f;
    float cameraFar = 1000.0f;
    float cameraVFov = 1.0f;
    float cameraAspectRatio = 1.7777778f;
    float cameraPos[3] = { 0.0f, 0.0f, 0.0f };
    float cameraUp[3] = { 0.0f, 1.0f, 0.0f };
    float cameraRight[3] = { 1.0f, 0.0f, 0.0f };
    float cameraFwd[3] = { 0.0f, 0.0f, 1.0f };
    bool hasCamera = false;

    float expectedShiftX = 0.0f;
    float expectedShiftY = 0.0f;
    bool hasExpectedShift = false;

    bool reset = false;
    double frameTimeDelta = 0.0;
    uint64_t frameId = 0;
    bool valid = false;
};

// NODIX r136: the game's depth from the DX9 bridge (dx9_depth.h) - R32F, resting in COMMON. Taken at the next Present
// as the frame's game data when nothing else gives it (DLSS MFG / XeSS MFG then get it in place of the flat depth).
void SuperMotionSetBridgeDepth(ID3D12Resource* depth, UINT width, UINT height, bool inverted);
void SuperMotionSetBridgeColor(ID3D12Resource* color, UINT width, UINT height); // NODIX r138j

class SuperMotionSwapChain final : public IDXGISwapChain4
{
  private:
    IDXGISwapChain1* _real = nullptr;
    IDXGISwapChain3* _real3 = nullptr;
    ID3D12Device* _device = nullptr;
    ID3D12CommandQueue* _gameQueue = nullptr;
    ID3D12CommandQueue* _computeQueue = nullptr;
    ID3D12CommandQueue* _presentQueue = nullptr;
    HWND _hwnd = nullptr;

    static constexpr UINT kMaxBuffers = 8;
    ID3D12Resource* _buffers[kMaxBuffers] = {};
    UINT _gameBufferCount = 0;
    DXGI_FORMAT _gameFormat = DXGI_FORMAT_UNKNOWN;
    UINT _gameFlags = 0;
    UINT _width = 0;
    UINT _height = 0;
    UINT _index = 0;

    ID3D12Fence* _gameFence = nullptr;
    UINT64 _gameFenceVal = 0;

    ID3D12CommandAllocator* _copyAlloc[kMaxBuffers] = {};
    ID3D12GraphicsCommandList* _copyList = nullptr;

    HANDLE _realWaitable = nullptr;
    HANDLE _gameWaitable = nullptr;

    ULONG _refCount = 1;
    bool _engineReady = false;

    std::mutex _nativeDataMutex;
    SuperMotionNativeFrameData _nativeData {};

    bool CreateGameBuffers(UINT count, UINT width, UINT height, DXGI_FORMAT format);
    void ReleaseGameBuffers();
    void DrainAllQueues();
    bool EnsureSuperMotionEngine(UINT width, UINT height, DXGI_FORMAT format);
    void ShutdownSuperMotionEngine();

  public:
    SuperMotionSwapChain(IDXGISwapChain1* real, ID3D12Device* device, ID3D12CommandQueue* gameQueue,
                         ID3D12CommandQueue* computeQueue, ID3D12CommandQueue* presentQueue, HWND hwnd,
                         const DXGI_SWAP_CHAIN_DESC1& gameDesc);
    ~SuperMotionSwapChain();

    bool IsReady() const { return _buffers[0] != nullptr && _real3 != nullptr; }
    IDXGISwapChain1* Real() const { return _real; }
    void SetNativeFrameData(const SuperMotionNativeFrameData& data);

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;

    // IDXGIObject
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID Name, UINT DataSize, const void* pData) override;
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID Name, const IUnknown* pUnknown) override;
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID Name, UINT* pDataSize, void* pData) override;
    HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void** ppParent) override;

    // IDXGIDeviceSubObject
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** ppDevice) override;

    // IDXGISwapChain
    HRESULT STDMETHODCALLTYPE Present(UINT SyncInterval, UINT Flags) override;
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT Buffer, REFIID riid, void** ppSurface) override;
    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL Fullscreen, IDXGIOutput* pTarget) override;
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* pFullscreen, IDXGIOutput** ppTarget) override;
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* pDesc) override;
    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat,
                                            UINT SwapChainFlags) override;
    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC* pNewTargetParameters) override;
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** ppOutput) override;
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* pStats) override;
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* pLastPresentCount) override;

    // IDXGISwapChain1
    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1* pDesc) override;
    HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pDesc) override;
    HRESULT STDMETHODCALLTYPE GetHwnd(HWND* pHwnd) override;
    HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID refiid, void** ppUnk) override;
    HRESULT STDMETHODCALLTYPE Present1(UINT SyncInterval, UINT PresentFlags,
                                       const DXGI_PRESENT_PARAMETERS* pPresentParameters) override;
    BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override;
    HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput** ppRestrictToOutput) override;
    HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA* pColor) override;
    HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA* pColor) override;
    HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION Rotation) override;
    HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION* pRotation) override;

    // IDXGISwapChain2
    HRESULT STDMETHODCALLTYPE SetSourceSize(UINT Width, UINT Height) override;
    HRESULT STDMETHODCALLTYPE GetSourceSize(UINT* pWidth, UINT* pHeight) override;
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT MaxLatency) override;
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* pMaxLatency) override;
    HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override;
    HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F* pMatrix) override;
    HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F* pMatrix) override;

    // IDXGISwapChain3
    UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override;
    HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE ColorSpace,
                                                     UINT* pColorSpaceSupport) override;
    HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE ColorSpace) override;
    HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT Format,
                                             UINT SwapChainFlags, const UINT* pCreationNodeMask,
                                             IUnknown* const* ppPresentQueue) override;

    // IDXGISwapChain4
    HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE Type, UINT Size, void* pMetaData) override;
};
