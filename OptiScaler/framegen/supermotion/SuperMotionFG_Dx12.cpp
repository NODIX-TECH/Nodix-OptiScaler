#include "pch.h"
#include "SuperMotionFG_Dx12.h"
#include <Config.h>
#include <State.h>
#include <menu/menu_overlay_dx.h>
#include <misc/DeferredRelease.h>
#include <cmath>
#include <d3dcompiler.h>

SuperMotionFG_Dx12::SuperMotionFG_Dx12() : IFGFeature_Dx12(), IFGFeature()
{
    _maxInterpolationCount = 5;
    _framesToInterpolate = std::clamp(Config::Instance()->SM_Multiplier.value_or_default() - 1, 1, 5);
}

SuperMotionFG_Dx12::~SuperMotionFG_Dx12()
{
    DestroyFGContext();
    ReleaseQueues();
}

void SuperMotionFG_Dx12::ReleaseObjects()
{
    for (size_t i = 0; i < BUFFER_COUNT; i++)
    {
        DeferredRelease::Release(_uiCommandAllocator[i]);
        DeferredRelease::Release(_uiCommandList[i]);
        DeferredRelease::Release(_scCommandAllocator[i]);
        DeferredRelease::Release(_scCommandList[i]);

        _scCommandListResetted[i] = false;
        _scAllocatorFenceValues[i] = 0;

        _uiCommandListResetted[i] = false;
        _uiAllocatorFenceValues[i] = 0;
    }

    ReleaseFences();
    ReleaseTaken();

    _renderUI.reset();
    _hudlessCompare.reset();

    ReleaseResourceCopies();
}

void SuperMotionFG_Dx12::CreateObjects(ID3D12Device* InDevice)
{
    _device = InDevice;

    if (_uiCommandAllocator[0] != nullptr)
        return;

    for (size_t i = 0; i < BUFFER_COUNT; i++)
    {
        _scCommandListResetted[i] = false;
        _scAllocatorFenceValues[i] = 0;
        _uiCommandListResetted[i] = false;
        _uiAllocatorFenceValues[i] = 0;

        InDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&_uiCommandAllocator[i]));
        _uiCommandAllocator[i]->SetName(std::format(L"_uiCommandAllocator[{}]", i).c_str());

        InDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, _uiCommandAllocator[i], NULL,
                                    IID_PPV_ARGS(&_uiCommandList[i]));
        _uiCommandList[i]->SetName(std::format(L"_uiCommandList[{}]", i).c_str());
        _uiCommandList[i]->Close();

        InDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&_scCommandAllocator[i]));
        _scCommandAllocator[i]->SetName(std::format(L"_scCommandAllocator[{}]", i).c_str());

        InDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, _scCommandAllocator[i], NULL,
                                    IID_PPV_ARGS(&_scCommandList[i]));
        _scCommandList[i]->SetName(std::format(L"_scCommandList[{}]", i).c_str());
        _scCommandList[i]->Close();
    }

    if (_uiFence == nullptr)
    {
        InDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&_uiFence));
        _uiFenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    }

    if (_scFence == nullptr)
    {
        InDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&_scFence));
        _scFenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    }
}

void SuperMotionFG_Dx12::ReleaseTaken()
{
    if (_takeFence != nullptr && _takeEvent != nullptr && _takeValue > 0)
        WaitForFenceValue(_takeFence, _takeEvent, _takeValue);

    for (int s = 0; s < kTakeRing; ++s)
    {
        for (int t = 0; t < kTakeTypes; ++t)
            DeferredRelease::Release(_taken[s][t]);
        DeferredRelease::Release(_takeAlloc[s]);
        _takeDone[s] = 0;
    }
    DeferredRelease::Release(_takeList);
    DeferredRelease::Release(_takeFence);
    DeferredRelease::Release(_depthPso);
    DeferredRelease::Release(_depthRoot);
    DeferredRelease::Release(_depthHeap);
    _depthFailed = false;
    if (_takeEvent != nullptr)
    {
        CloseHandle(_takeEvent);
        _takeEvent = nullptr;
    }
    _takeValue = 0;
}

// A copy of one of the game's inputs, recorded on `list` (sent on the game's queue at its Present, before anything of
// its next frame): into the ring's own texture for this slot, readable by shaders at rest. Null: not copied.
ID3D12Resource* SuperMotionFG_Dx12::TakeAtPresent(ID3D12GraphicsCommandList* list, int slot, int what, ID3D12Resource* source,
                                                   D3D12_RESOURCE_STATES state, bool depth)
{
    if (list == nullptr || source == nullptr || _device == nullptr)
        return nullptr;

    ID3D12Resource*& into = _taken[slot][what];
    ID3D12Resource* before = into;
    // (Depth as R32_FLOAT, no depth-stencil flag - a picture shaders can read; the rest as they are.)
    if (!CreateBufferResource(_device, source, D3D12_RESOURCE_STATE_COPY_DEST, &into, depth, depth))
        return nullptr;
    if (before != nullptr && into == before)
        ResourceBarrier(list, into, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);

    if (state != D3D12_RESOURCE_STATE_COPY_SOURCE)
        ResourceBarrier(list, source, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyResource(into, source);
    if (state != D3D12_RESOURCE_STATE_COPY_SOURCE)
        ResourceBarrier(list, source, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
    ResourceBarrier(list, into, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    return into;
}

ID3D12Resource* SuperMotionFG_Dx12::TakeDepth(ID3D12GraphicsCommandList* list, int slot, ID3D12Resource* source,
                                               D3D12_RESOURCE_STATES state, UINT width, UINT height)
{
    if (list == nullptr || source == nullptr || _device == nullptr || _depthFailed)
        return nullptr;

    // How a shader reads each depth: its depth plane only.
    DXGI_FORMAT read = DXGI_FORMAT_UNKNOWN;
    switch (source->GetDesc().Format)
    {
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT:
        read = DXGI_FORMAT_R32_FLOAT;
        break;
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        read = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        break;
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        read = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        break;
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_UNORM:
        read = DXGI_FORMAT_R16_UNORM;
        break;
    default:
        return nullptr;
    }

    {
        static DXGI_FORMAT said = DXGI_FORMAT_UNKNOWN;
        if (said != source->GetDesc().Format)
        {
            said = source->GetDesc().Format;
            LOG_INFO("[SuperMotion] the game's depth is format {} - taken at its Present as R32_FLOAT", (UINT) said);
        }
    }

    if (_depthPso == nullptr)
    {
        static const char hlsl[] = R"(
cbuffer K : register(b0) { uint w; uint h; };
Texture2D<float> Src : register(t0);
RWTexture2D<float> Dst : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= w || id.y >= h) return;
    Dst[id.xy] = Src.Load(int3(id.xy, 0));
}
)";
        D3D12_DESCRIPTOR_RANGE ranges[2] = { { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 },
                                             { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1 } };
        D3D12_ROOT_PARAMETER params[2] = {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.Num32BitValues = 2;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 2;
        params[1].DescriptorTable.pDescriptorRanges = ranges;
        D3D12_ROOT_SIGNATURE_DESC rdesc = { 2, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
        ID3DBlob *sig = nullptr, *err = nullptr, *code = nullptr;
        bool ok = SUCCEEDED(D3D12SerializeRootSignature(&rdesc, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) &&
                  SUCCEEDED(_device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&_depthRoot)));
        if (err) { err->Release(); err = nullptr; }
        ok = ok && SUCCEEDED(D3DCompile(hlsl, sizeof(hlsl) - 1, "nodix-depth-take.hlsl", nullptr, nullptr, "main", "cs_5_0",
                                        D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err));
        if (ok)
        {
            D3D12_COMPUTE_PIPELINE_STATE_DESC pso = {};
            pso.pRootSignature = _depthRoot;
            pso.CS = { code->GetBufferPointer(), code->GetBufferSize() };
            ok = SUCCEEDED(_device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&_depthPso)));
        }
        D3D12_DESCRIPTOR_HEAP_DESC hdesc = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kTakeRing * 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
        ok = ok && SUCCEEDED(_device->CreateDescriptorHeap(&hdesc, IID_PPV_ARGS(&_depthHeap)));
        if (sig) sig->Release();
        if (err) err->Release();
        if (code) code->Release();
        if (!ok)
        {
            LOG_ERROR("[SuperMotion] the depth take pass could not be made");
            _depthFailed = true;
            return nullptr;
        }
    }

    ID3D12Resource*& into = _taken[slot][1];
    if (into != nullptr && (into->GetDesc().Width != width || into->GetDesc().Height != height))
        DeferredRelease::Release(into);
    bool fresh = false;
    if (into == nullptr)
    {
        D3D12_HEAP_PROPERTIES heap = { D3D12_HEAP_TYPE_DEFAULT };
        D3D12_RESOURCE_DESC d = {};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = width; d.Height = height; d.DepthOrArraySize = 1; d.MipLevels = 1;
        d.Format = DXGI_FORMAT_R32_FLOAT; d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                    IID_PPV_ARGS(&into))))
            return nullptr;
        fresh = true;
    }

    const UINT step = _device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = _depthHeap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = _depthHeap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += static_cast<SIZE_T>(slot) * 2 * step;
    gpu.ptr += static_cast<UINT64>(slot) * 2 * step;
    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    sd.Format = read;
    _device->CreateShaderResourceView(source, &sd, cpu);
    cpu.ptr += step;
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    ud.Format = DXGI_FORMAT_R32_FLOAT;
    _device->CreateUnorderedAccessView(into, nullptr, &ud, cpu);

    const D3D12_RESOURCE_STATES readState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    if (state != readState)
        ResourceBarrier(list, source, state, readState);
    if (!fresh)
        ResourceBarrier(list, into, readState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    const UINT k[2] = { width, height };
    list->SetDescriptorHeaps(1, &_depthHeap);
    list->SetComputeRootSignature(_depthRoot);
    list->SetPipelineState(_depthPso);
    list->SetComputeRoot32BitConstants(0, 2, k, 0);
    list->SetComputeRootDescriptorTable(1, gpu);
    list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);

    ResourceBarrier(list, into, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, readState);
    if (state != readState)
        ResourceBarrier(list, source, readState, state);
    return into;
}

bool SuperMotionFG_Dx12::CreateQueues(ID3D12Device* device)
{
    if (_computeQueue != nullptr && _presentQueue != nullptr)
        return true;

    ReleaseQueues();

    D3D12_COMMAND_QUEUE_DESC qDesc {};
    qDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    qDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;

    if (FAILED(device->CreateCommandQueue(&qDesc, IID_PPV_ARGS(&_computeQueue))))
    {
        qDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        if (FAILED(device->CreateCommandQueue(&qDesc, IID_PPV_ARGS(&_computeQueue))))
        {
            LOG_ERROR("[SuperMotion] Failed to create direct work queue");
            return false;
        }
    }

    qDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
    if (FAILED(device->CreateCommandQueue(&qDesc, IID_PPV_ARGS(&_presentQueue))))
    {
        qDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        if (FAILED(device->CreateCommandQueue(&qDesc, IID_PPV_ARGS(&_presentQueue))))
        {
            LOG_ERROR("[SuperMotion] Failed to create present queue");
            ReleaseQueues();
            return false;
        }
    }

    return true;
}

void SuperMotionFG_Dx12::ReleaseQueues()
{
    if (_presentQueue != nullptr)
    {
        _presentQueue->Release();
        _presentQueue = nullptr;
    }

    if (_computeQueue != nullptr)
    {
        _computeQueue->Release();
        _computeQueue = nullptr;
    }
}

bool SuperMotionFG_Dx12::CreateSwapchainInternal(IDXGIFactory* factory, ID3D12CommandQueue* cmdQueue,
                                                 DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** swapChain)
{
    if (factory == nullptr || cmdQueue == nullptr || desc == nullptr || swapChain == nullptr)
        return false;

    DXGI_SWAP_CHAIN_DESC1 desc1 {};
    desc1.Width = desc->BufferDesc.Width;
    desc1.Height = desc->BufferDesc.Height;
    desc1.Format = desc->BufferDesc.Format;
    desc1.Stereo = FALSE;
    desc1.SampleDesc = desc->SampleDesc;
    desc1.BufferUsage = desc->BufferUsage;
    desc1.BufferCount = desc->BufferCount;
    desc1.Scaling = DXGI_SCALING_STRETCH;
    desc1.SwapEffect = desc->SwapEffect;
    desc1.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
    desc1.Flags = desc->Flags;

    DXGI_SWAP_CHAIN_FULLSCREEN_DESC fsDesc {};
    fsDesc.RefreshRate = desc->BufferDesc.RefreshRate;
    fsDesc.ScanlineOrdering = desc->BufferDesc.ScanlineOrdering;
    fsDesc.Scaling = desc->BufferDesc.Scaling;
    fsDesc.Windowed = desc->Windowed;

    IDXGISwapChain1* sc1 = nullptr;
    bool ok = CreateSwapchain1Internal(factory, cmdQueue, desc->OutputWindow, &desc1, &fsDesc, &sc1);
    if (ok)
        *swapChain = sc1;

    return ok;
}

bool SuperMotionFG_Dx12::CreateSwapchain1Internal(IDXGIFactory* factory, ID3D12CommandQueue* cmdQueue, HWND hwnd,
                                                  DXGI_SWAP_CHAIN_DESC1* desc,
                                                  DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc,
                                                  IDXGISwapChain1** swapChain)
{
    if (factory == nullptr || cmdQueue == nullptr || desc == nullptr || swapChain == nullptr)
        return false;

    IDXGIFactory* realFactory = nullptr;
    ID3D12CommandQueue* queue = nullptr;

    if (!CheckForRealObject(__FUNCTION__, factory, (IUnknown**) &realFactory))
        realFactory = factory;

    if (!CheckForRealObject(__FUNCTION__, cmdQueue, (IUnknown**) &queue))
        queue = cmdQueue;

    Microsoft::WRL::ComPtr<IDXGIFactory2> factory2;
    if (FAILED(realFactory->QueryInterface(IID_PPV_ARGS(&factory2))))
        return false;

    ID3D12Device* device = nullptr;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))))
        return false;

    _device = device;
    _gameCommandQueue = queue;
    _hwnd = hwnd;

    if (!CreateQueues(device))
    {
        device->Release();
        return false;
    }

    CreateObjects(device);

    DXGI_SWAP_CHAIN_DESC1 realDesc = *desc;
    realDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    realDesc.BufferCount = (std::min)((std::max)(desc->BufferCount, 5u), (UINT) DXGI_MAX_SWAP_CHAIN_BUFFERS);
    realDesc.Flags =
        (desc->Flags & ~DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) | DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

    IDXGISwapChain1* real = nullptr;
    HRESULT hr = factory2->CreateSwapChainForHwnd(_presentQueue, hwnd, &realDesc, pFullscreenDesc, nullptr, &real);
    if (FAILED(hr) || real == nullptr)
    {
        realDesc.Flags = desc->Flags & ~DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        hr = factory2->CreateSwapChainForHwnd(_presentQueue, hwnd, &realDesc, pFullscreenDesc, nullptr, &real);
        if (FAILED(hr) || real == nullptr)
        {
            realDesc.BufferCount = desc->BufferCount;
            hr = factory2->CreateSwapChainForHwnd(_presentQueue, hwnd, &realDesc, pFullscreenDesc, nullptr, &real);
            if (FAILED(hr) || real == nullptr)
            {
                LOG_ERROR("[SuperMotion] CreateSwapChainForHwnd failed: {:X}", (UINT) hr);
                ReleaseQueues();
                device->Release();
                return false;
            }
        }
    }

    auto* wrapped = new SuperMotionSwapChain(real, device, queue, _computeQueue, _presentQueue, hwnd, *desc);
    real->Release();
    device->Release();

    if (!wrapped->IsReady())
    {
        wrapped->Release();
        ReleaseQueues();
        return false;
    }

    _proxy = wrapped;
    _swapChain = wrapped;
    *swapChain = wrapped;
    _isActive = true;

    LOG_INFO("[SuperMotion] Created NODIX SuperMotion swapchain ({}x{}, format={})", desc->Width, desc->Height,
             (UINT) desc->Format);
    return true;
}

bool SuperMotionFG_Dx12::ReleaseSwapchain(HWND hwnd)
{
    if (hwnd != _hwnd || _hwnd == NULL)
        return false;

    MenuOverlayDx::CleanupRenderTarget(true, NULL);
    DestroyFGContext();
    ReleaseQueues();
    _proxy = nullptr;
    _swapChain = nullptr;
    _hwnd = NULL;
    return true;
}

void SuperMotionFG_Dx12::CreateContext(ID3D12Device* device, FG_Constants& fgConstants)
{
    _constants = fgConstants;
    _maxInterpolationCount = 5;
    _framesToInterpolate = Config::Instance()->FGInterpolationCount(
        std::clamp(Config::Instance()->SM_Multiplier.value_or_default() - 1, 1, 5));
    CreateObjects(device);
}

void SuperMotionFG_Dx12::Activate()
{
    _isActive = true;
}

void SuperMotionFG_Dx12::Deactivate()
{
    _isActive = false;
    _hasPrevCameraFwd = false;
}

void SuperMotionFG_Dx12::DestroyFGContext()
{
    Deactivate();
    ReleaseObjects();
}

bool SuperMotionFG_Dx12::Shutdown()
{
    MenuOverlayDx::CleanupRenderTarget(true, NULL);
    DestroyFGContext();
    ReleaseQueues();
    return true;
}

void SuperMotionFG_Dx12::EvaluateState(ID3D12Device* device, FG_Constants& fgConstants)
{
    _constants = fgConstants;
    if (_uiCommandAllocator[0] == nullptr && device != nullptr)
        CreateObjects(device);

    _maxInterpolationCount = 5;
    _framesToInterpolate = Config::Instance()->FGInterpolationCount(
        std::clamp(Config::Instance()->SM_Multiplier.value_or_default() - 1, 1, 5));
    _isActive = Config::Instance()->IsFGEnabled();
}

bool SuperMotionFG_Dx12::Present()
{
    UINT64 willDispatchFrame = 0;
    auto dispatchIndex = GetDispatchIndex(willDispatchFrame);
    auto fIndex = dispatchIndex < 0 ? GetIndex() : dispatchIndex;

    const int defaultCount = std::clamp(Config::Instance()->SM_Multiplier.value_or_default() - 1, 1, 5);
    _framesToInterpolate = Config::Instance()->FGInterpolationCount(defaultCount);
    if (Config::Instance()->FGFollowsGame() && _framesToInterpolate > 0)
        Config::Instance()->SM_Multiplier = static_cast<int>(_framesToInterpolate) + 1;

    if (_proxy != nullptr)
    {
        SuperMotionNativeFrameData nativeData {};
        nativeData.valid = true;
        nativeData.frameId = _fgFramePresentId;
        nativeData.reset = (_reset[fIndex] != 0);
        nativeData.frameTimeDelta = _ftDelta[fIndex];
        nativeData.jitterX = _jitterX[fIndex];
        nativeData.jitterY = _jitterY[fIndex];
        nativeData.mvScaleX = _mvScaleX[fIndex];
        nativeData.mvScaleY = _mvScaleY[fIndex];
        nativeData.isLowResMV = !_constants.flags[FG_Flags::DisplayResolutionMVs];
        nativeData.isJitteredMV = _constants.flags[FG_Flags::JitteredMVs];
        nativeData.isInvertedDepth = _constants.flags[FG_Flags::InvertedDepth];
        nativeData.isInfiniteDepth = _constants.flags[FG_Flags::InfiniteDepth];

        // Which of them are the game's own textures (no copy of OptiScaler's): those are taken at this Present.
        bool gameOwn[kTakeTypes] = {};
        {
            std::shared_lock<std::shared_mutex> lock(_resourceMutex[fIndex]);

            if (IsResourceReady(FG_ResourceType::Velocity, fIndex))
            {
                auto& vel = _frameResources[fIndex][FG_ResourceType::Velocity];
                nativeData.velocity = vel.GetResource();
                gameOwn[0] = vel.copy == nullptr;
                nativeData.velocityState =
                    (vel.copy != nullptr) ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : vel.state;
                nativeData.velocityWidth = static_cast<UINT>(vel.width);
                nativeData.velocityHeight = vel.height;
                if ((nativeData.velocityWidth == 0 || nativeData.velocityHeight == 0) && nativeData.velocity != nullptr)
                {
                    auto d = nativeData.velocity->GetDesc();
                    nativeData.velocityWidth = static_cast<UINT>(d.Width);
                    nativeData.velocityHeight = d.Height;
                }
            }

            if (IsResourceReady(FG_ResourceType::Depth, fIndex))
            {
                auto& dep = _frameResources[fIndex][FG_ResourceType::Depth];
                nativeData.depth = dep.GetResource();
                gameOwn[1] = dep.copy == nullptr;
                nativeData.depthState =
                    (dep.copy != nullptr) ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : dep.state;
                nativeData.depthWidth = static_cast<UINT>(dep.width);
                nativeData.depthHeight = dep.height;
                if ((nativeData.depthWidth == 0 || nativeData.depthHeight == 0) && nativeData.depth != nullptr)
                {
                    auto d = nativeData.depth->GetDesc();
                    nativeData.depthWidth = static_cast<UINT>(d.Width);
                    nativeData.depthHeight = d.Height;
                }
            }

            if (IsResourceReady(FG_ResourceType::HudlessColor, fIndex))
            {
                auto& hudless = _frameResources[fIndex][FG_ResourceType::HudlessColor];
                nativeData.hudless = hudless.GetResource();
                gameOwn[2] = hudless.copy == nullptr;
                nativeData.hudlessState =
                    (hudless.copy != nullptr) ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : hudless.state;
                nativeData.hudlessWidth = static_cast<UINT>(hudless.width);
                nativeData.hudlessHeight = hudless.height;
                if ((nativeData.hudlessWidth == 0 || nativeData.hudlessHeight == 0) && nativeData.hudless != nullptr)
                {
                    auto d = nativeData.hudless->GetDesc();
                    nativeData.hudlessWidth = static_cast<UINT>(d.Width);
                    nativeData.hudlessHeight = d.Height;
                }
            }

            if (IsResourceReady(FG_ResourceType::UIColor, fIndex))
            {
                auto& ui = _frameResources[fIndex][FG_ResourceType::UIColor];
                nativeData.ui = ui.GetResource();
                gameOwn[3] = ui.copy == nullptr;
                nativeData.uiState =
                    (ui.copy != nullptr) ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : ui.state;
                nativeData.uiWidth = static_cast<UINT>(ui.width);
                nativeData.uiHeight = ui.height;
                if ((nativeData.uiWidth == 0 || nativeData.uiHeight == 0) && nativeData.ui != nullptr)
                {
                    auto d = nativeData.ui->GetDesc();
                    nativeData.uiWidth = static_cast<UINT>(d.Width);
                    nativeData.uiHeight = d.Height;
                }
            }
        }

        // The game's own textures copied now, on the game's queue, before anything of its next frame (which clears
        // them): what the engine reads after this Present is this frame's.
        if (_gameCommandQueue != nullptr && _device != nullptr &&
            (gameOwn[0] || gameOwn[1] || gameOwn[2] || gameOwn[3] || nativeData.depth != nullptr || nativeData.velocity != nullptr))
        {
            if (_takeList == nullptr)
            {
                for (int s = 0; s < kTakeRing; ++s)
                    _device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&_takeAlloc[s]));
                if (_takeAlloc[0] != nullptr &&
                    SUCCEEDED(_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, _takeAlloc[0], nullptr,
                                                         IID_PPV_ARGS(&_takeList))))
                    _takeList->Close();
                _device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&_takeFence));
                _takeEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
            }

            const int slot = static_cast<int>(_takeTurn++ % kTakeRing);
            if (_takeList != nullptr && _takeAlloc[slot] != nullptr && _takeFence != nullptr &&
                WaitForFenceValue(_takeFence, _takeEvent, _takeDone[slot]) && SUCCEEDED(_takeAlloc[slot]->Reset()) &&
                SUCCEEDED(_takeList->Reset(_takeAlloc[slot], nullptr)))
            {
                // (r109: always - also where OptiScaler holds a copy of its own - so that the frame BEFORE's vectors are
                // still there for the next pair, as the depth below: SMFG moves what only that frame shows by them.)
                if (nativeData.velocity != nullptr)
                {
                    if (auto* t = TakeAtPresent(_takeList, slot, 0, nativeData.velocity, nativeData.velocityState, false))
                    {
                        nativeData.velocity = t;
                        nativeData.velocityState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                        if (_lastVelSlot >= 0 && _lastVelSlot != slot)
                            nativeData.velocityBefore = _taken[_lastVelSlot][0];
                        _lastVelSlot = slot;
                    }
                    else
                    {
                        _lastVelSlot = -1;
                    }
                }
                // The depth always - also where OptiScaler holds a copy of its own: into the ring as R32_FLOAT, so that
                // the frame BEFORE's depth is still there for the next pair. (Taken only when it was the game's own
                // texture, it never was in Cyberpunk: the generator had no depth of the frame before, could not tell
                // that a weapon or a car had stood in front of a place there, and mixed it in - drawn twice.)
                if (nativeData.depth != nullptr)
                {
                    const auto dd = nativeData.depth->GetDesc();
                    if (auto* t = TakeDepth(_takeList, slot, nativeData.depth, nativeData.depthState, static_cast<UINT>(dd.Width), dd.Height))
                    {
                        nativeData.depth = t;
                        nativeData.depthState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                        // (And the frame before's, taken at its own Present into the slot before.)
                        if (_lastDepthSlot >= 0 && _lastDepthSlot != slot)
                            nativeData.depthBefore = _taken[_lastDepthSlot][1];
                        _lastDepthSlot = slot;
                    }
                    else
                    {
                        _lastDepthSlot = -1;
                    }
                }
                if (gameOwn[2] && nativeData.hudless != nullptr)
                {
                    if (auto* t = TakeAtPresent(_takeList, slot, 2, nativeData.hudless, nativeData.hudlessState, false))
                    {
                        nativeData.hudless = t;
                        nativeData.hudlessState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                    }
                }
                if (gameOwn[3] && nativeData.ui != nullptr)
                {
                    if (auto* t = TakeAtPresent(_takeList, slot, 3, nativeData.ui, nativeData.uiState, false))
                    {
                        nativeData.ui = t;
                        nativeData.uiState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                    }
                }
                if (SUCCEEDED(_takeList->Close()))
                {
                    _gameCommandQueue->ExecuteCommandLists(1, reinterpret_cast<ID3D12CommandList**>(&_takeList));
                    _gameCommandQueue->Signal(_takeFence, ++_takeValue);
                    _takeDone[slot] = _takeValue;
                }
            }
        }

        const float fwdLenSq = _cameraForward[fIndex][0] * _cameraForward[fIndex][0] +
                               _cameraForward[fIndex][1] * _cameraForward[fIndex][1] +
                               _cameraForward[fIndex][2] * _cameraForward[fIndex][2];
        const float rightLenSq = _cameraRight[fIndex][0] * _cameraRight[fIndex][0] +
                                 _cameraRight[fIndex][1] * _cameraRight[fIndex][1] +
                                 _cameraRight[fIndex][2] * _cameraRight[fIndex][2];
        const float upLenSq = _cameraUp[fIndex][0] * _cameraUp[fIndex][0] +
                              _cameraUp[fIndex][1] * _cameraUp[fIndex][1] +
                              _cameraUp[fIndex][2] * _cameraUp[fIndex][2];

        if (_cameraVFov[fIndex] > 0.01f && fwdLenSq > 0.25f && rightLenSq > 0.25f && upLenSq > 0.25f)
        {
            nativeData.hasCamera = true;
            nativeData.cameraNear = _cameraNear[fIndex];
            nativeData.cameraFar = _cameraFar[fIndex];
            nativeData.cameraVFov = _cameraVFov[fIndex];
            nativeData.cameraAspectRatio = _cameraAspectRatio[fIndex] > 0.1f ? _cameraAspectRatio[fIndex] : (16.0f / 9.0f);

            const float invFwd = 1.0f / std::sqrt(fwdLenSq);
            const float invRight = 1.0f / std::sqrt(rightLenSq);
            const float invUp = 1.0f / std::sqrt(upLenSq);

            for (int i = 0; i < 3; ++i)
            {
                nativeData.cameraPos[i] = _cameraPosition[fIndex][i];
                nativeData.cameraFwd[i] = _cameraForward[fIndex][i] * invFwd;
                nativeData.cameraRight[i] = _cameraRight[fIndex][i] * invRight;
                nativeData.cameraUp[i] = _cameraUp[fIndex][i] * invUp;
            }

            if (_hasPrevCameraFwd && !nativeData.reset)
            {
                const float rx = _prevCameraFwd[0] * nativeData.cameraRight[0] +
                                 _prevCameraFwd[1] * nativeData.cameraRight[1] +
                                 _prevCameraFwd[2] * nativeData.cameraRight[2];
                const float ry = _prevCameraFwd[0] * nativeData.cameraUp[0] +
                                 _prevCameraFwd[1] * nativeData.cameraUp[1] +
                                 _prevCameraFwd[2] * nativeData.cameraUp[2];
                const float rz = _prevCameraFwd[0] * nativeData.cameraFwd[0] +
                                 _prevCameraFwd[1] * nativeData.cameraFwd[1] +
                                 _prevCameraFwd[2] * nativeData.cameraFwd[2];
                const float tanHalfVFov = std::tan(nativeData.cameraVFov * 0.5f);

                if (rz > 0.1f && tanHalfVFov > 1e-4f)
                {
                    DXGI_SWAP_CHAIN_DESC1 scDesc {};
                    UINT scW = 1920, scH = 1080;
                    if (_proxy->GetDesc1(&scDesc) == S_OK && scDesc.Width > 0 && scDesc.Height > 0)
                    {
                        scW = scDesc.Width;
                        scH = scDesc.Height;
                    }
                    const float aspect = nativeData.cameraAspectRatio > 0.1f
                                             ? nativeData.cameraAspectRatio
                                             : (static_cast<float>(scW) / static_cast<float>((std::max)(1u, scH)));
                    const float ndcX = (rx / rz) / (tanHalfVFov * aspect);
                    const float ndcY = (ry / rz) / tanHalfVFov;
                    nativeData.expectedShiftX = ndcX * (0.5f * static_cast<float>(scW));
                    nativeData.expectedShiftY = -ndcY * (0.5f * static_cast<float>(scH));
                    nativeData.hasExpectedShift = true;
                }
            }

            for (int i = 0; i < 3; ++i)
                _prevCameraFwd[i] = nativeData.cameraFwd[i];
            _hasPrevCameraFwd = true;
        }
        else if (nativeData.reset)
        {
            _hasPrevCameraFwd = false;
        }

        // Only what the game really handed over for this frame counts: with nothing in the slot its reset flag and
        // camera are another frame's (a stale reset read every frame turned every pair into a "cut": no frames in
        // between at all).
        nativeData.valid = nativeData.velocity != nullptr || nativeData.depth != nullptr ||
                           nativeData.hudless != nullptr || nativeData.ui != nullptr;
        if (!nativeData.valid)
        {
            nativeData.reset = false;
            nativeData.hasExpectedShift = false;
        }

        _proxy->SetNativeFrameData(nativeData);
    }

    if (_uiCommandListResetted[fIndex] && _gameCommandQueue != nullptr)
    {
        if (_uiCommandList[fIndex]->Close() == S_OK)
            _gameCommandQueue->ExecuteCommandLists(1, (ID3D12CommandList**) &_uiCommandList[fIndex]);

        _gameCommandQueue->Signal(_uiFence, _uiAllocatorFenceValues[fIndex]);
        _uiCommandListResetted[fIndex] = false;
    }

    _fgFramePresentId++;
    SubmitSCCommandList(fIndex);

    return _isActive;
}

bool SuperMotionFG_Dx12::SetResource(Dx12Resource* inputResource)
{
    if (inputResource == nullptr || inputResource->resource == nullptr)
        return false;

    auto fIndex = inputResource->frameIndex < 0 ? GetIndex() : inputResource->frameIndex;
    if (fIndex < 0 || fIndex >= BUFFER_COUNT)
        fIndex = GetIndex();

    if (_device == nullptr)
        inputResource->resource->GetDevice(IID_PPV_ARGS(&_device));

    std::unique_lock<std::shared_mutex> lock(_resourceMutex[fIndex]);

    if (IsActive() && inputResource->validity == FG_ResourceValidity::ValidNow)
        inputResource->validity = FG_ResourceValidity::ValidButMakeCopy;

    auto fResource = &_frameResources[fIndex][inputResource->type];
    *fResource = *inputResource;

    if (inputResource->type == FG_ResourceType::UIColor)
        _noUi[fIndex] = false;
    else if (inputResource->type == FG_ResourceType::HudlessColor)
        _noHudless[fIndex] = false;

    if (WillFlip(fResource))
    {
        FlipResource(fResource, fIndex);
    }
    else if (inputResource->cmdList != nullptr && fResource->validity == FG_ResourceValidity::ValidButMakeCopy)
    {
        // The slot's copy from before is reused (CreateBufferResource keeps it while the size and format match),
        // as FSR FG / XeFG do. Starting from nullptr every frame made a new copy of every motion vector, depth,
        // HUDless and UI texture each frame and dropped the old one: +1 GB of VRAM every 2 s in Cyberpunk with
        // DLSS FG on (21 GB on a 12 GB card), the game down to 12 FPS.
        ID3D12Resource* copyOutput = nullptr;
        if (_resourceCopy[fIndex].contains(inputResource->type))
            copyOutput = _resourceCopy[fIndex].at(inputResource->type);

        // A copy kept from before was left readable by shaders (below); it is written again here. (Of a different
        // size it is let go and a new one made, already a copy destination: the barrier then touched the old one,
        // still alive until DeferredRelease lets it go.)
        if (copyOutput != nullptr)
            ResourceBarrier(inputResource->cmdList, copyOutput, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                            D3D12_RESOURCE_STATE_COPY_DEST);

        CopyResource(inputResource->cmdList, inputResource->resource, &copyOutput, inputResource->state);

        if (copyOutput == nullptr)
        {
            LOG_WARN("[SuperMotion] CopyResource failed for type: {}", (UINT) inputResource->type);
            return false;
        }

        ResourceBarrier(inputResource->cmdList, copyOutput, D3D12_RESOURCE_STATE_COPY_DEST,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        fResource->copy = copyOutput;
        _resourceCopy[fIndex][inputResource->type] = copyOutput;
    }

    SetResourceReady(inputResource->type, fIndex);
    return true;
}

void SuperMotionFG_Dx12::SetCommandQueue(FG_ResourceType type, ID3D12CommandQueue* queue)
{
    if (queue != nullptr)
        _gameCommandQueue = queue;
}
