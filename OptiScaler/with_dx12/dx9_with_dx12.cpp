#include "pch.h"
#include "dx9_with_dx12.h"

#include <Config.h>
#include <State.h>
#include <Util.h>

#include <hooks/Dxgi_Hooks.h>
#include <hooks/DxgiFactory_Hooks.h>
#include <hooks/FG_Hooks.h>
#include <menu/menu_overlay_dx.h>
#include <proxies/Dxgi_Proxy.h>
#include <proxies/KernelBase_Proxy.h>
#include <proxies/Ntdll_Proxy.h>
#include <with_dx12/with_dx12.h>

#include <future>
#include <framegen/supermotion/SuperMotionSwapChain.h>

extern bool _skipDx11Create;

namespace
{
template <typename T> void SafeRelease(T*& value)
{
    if (value != nullptr)
    {
        value->Release();
        value = nullptr;
    }
}

void SafeCloseHandle(HANDLE& value)
{
    if (value != nullptr)
    {
        CloseHandle(value);
        value = nullptr;
    }
}

void TransitionDx12Resource(ID3D12GraphicsCommandList* cmdList, ID3D12Resource* resource,
                            D3D12_RESOURCE_STATES beforeState, D3D12_RESOURCE_STATES afterState)
{
    if (cmdList == nullptr || resource == nullptr || beforeState == afterState)
        return;

    D3D12_RESOURCE_BARRIER barrier {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = beforeState;
    barrier.Transition.StateAfter = afterState;
    cmdList->ResourceBarrier(1, &barrier);
}

UINT ValidPresentFlagsForSwapchain(IDXGISwapChain* swapchain, UINT syncInterval, UINT flags)
{
    if ((flags & DXGI_PRESENT_ALLOW_TEARING) == 0)
        return flags;

    DXGI_SWAP_CHAIN_DESC desc {};
    if (syncInterval != 0 || swapchain == nullptr || FAILED(swapchain->GetDesc(&desc)) ||
        (desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) == 0 || !desc.Windowed)
    {
        flags &= ~DXGI_PRESENT_ALLOW_TEARING;
    }

    return flags;
}
} // namespace

Dx9wDx12Bridge::~Dx9wDx12Bridge()
{
    Shutdown();
}

bool Dx9wDx12Bridge::Init(IDirect3DDevice9* d3d9Device, HWND gameHwnd, HWND hiddenHwnd, UINT width, UINT height,
                          UINT presentationInterval, bool wasFullscreen)
{
    std::lock_guard<std::mutex> lock(_mutex);

    if (d3d9Device == nullptr || gameHwnd == nullptr || hiddenHwnd == nullptr || width == 0 || height == 0)
        return false;

    _d3d9Device = d3d9Device;
    _isD3D9Ex = false;
    {
        IDirect3DDevice9Ex* devEx = nullptr;
        if (SUCCEEDED(_d3d9Device->QueryInterface(IID_PPV_ARGS(&devEx))) && devEx != nullptr)
        {
            _isD3D9Ex = true;
            devEx->Release();
        }
    }
    _gameHwnd = gameHwnd;
    _hiddenHwnd = hiddenHwnd;
    _width = width;
    _height = height;
    _presentationInterval = presentationInterval;
    _wasFullscreen = wasFullscreen;

    if (DxgiProxy::Module() == nullptr)
    {
        DxgiProxy::Init();
        DxgiHooks::Hook();
    }

    IDXGIFactory2* factory2 = nullptr;
    auto createFactory2 = DxgiProxy::CreateDxgiFactory2_Hooked();
    if (createFactory2 == nullptr)
        createFactory2 = DxgiProxy::CreateDxgiFactory2_();

    HRESULT hr = E_FAIL;
    if (createFactory2 != nullptr)
        hr = createFactory2(0, __uuidof(IDXGIFactory2), &factory2);
    else
        hr = ::CreateDXGIFactory2(0, IID_PPV_ARGS(&factory2));

    if (FAILED(hr) || factory2 == nullptr)
    {
        LOG_ERROR("Dx9wDx12: failed to create IDXGIFactory2: {:X}", (UINT) hr);
        _isD3D9Ex = false;
        _d3d9Device = nullptr;
        return false;
    }

    if (!Config::Instance()->DxgiFactoryWrapping.value_or_default())
        DxgiFactoryHooks::HookToFactory(factory2, false);

    // Match the D3D12 adapter to the D3D9Ex adapter LUID when available
    IDXGIAdapter* matchedAdapter = nullptr;
    if (_isD3D9Ex)
    {
        IDirect3D9* d3d9Obj = nullptr;
        if (SUCCEEDED(_d3d9Device->GetDirect3D(&d3d9Obj)) && d3d9Obj != nullptr)
        {
            IDirect3D9Ex* d3d9ExObj = nullptr;
            D3DDEVICE_CREATION_PARAMETERS cp {};
            LUID luid {};
            if (SUCCEEDED(_d3d9Device->GetCreationParameters(&cp)) &&
                SUCCEEDED(d3d9Obj->QueryInterface(IID_PPV_ARGS(&d3d9ExObj))) &&
                SUCCEEDED(d3d9ExObj->GetAdapterLUID(cp.AdapterOrdinal, &luid)))
            {
                IDXGIAdapter1* ad1 = nullptr;
                for (UINT i = 0; factory2->EnumAdapters1(i, &ad1) != DXGI_ERROR_NOT_FOUND; ++i)
                {
                    DXGI_ADAPTER_DESC1 desc1 {};
                    if (SUCCEEDED(ad1->GetDesc1(&desc1)) &&
                        memcmp(&desc1.AdapterLuid, &luid, sizeof(LUID)) == 0)
                    {
                        matchedAdapter = ad1;
                        break;
                    }
                    ad1->Release();
                }
            }
            SafeRelease(d3d9ExObj);
            d3d9Obj->Release();
        }
    }

    _dx12Device = WithDx12::RequestD3D12Device(D3D_FEATURE_LEVEL_11_0, matchedAdapter);
    if (matchedAdapter != nullptr)
        matchedAdapter->Release();

    _dx12Queue = WithDx12::GetD3D12CommandQueue();
    if (_dx12Device == nullptr || _dx12Queue == nullptr)
    {
        LOG_ERROR("Dx9wDx12: failed to create D3D12 device/queue");
        factory2->Release();
        _isD3D9Ex = false;
        _d3d9Device = nullptr;
        return false;
    }

    _dx12Device->AddRef();
    _dx12Queue->AddRef();
    _tearingSupported = DxgiFactoryHooks::IsTearingSupported(factory2);
    factory2->Release();

    State::Instance().api = API::DX9;
    State::Instance().swapchainApi = API::DX12;
    State::Instance().swapchainInteropApi = SwapchainInteropApi::Dx9wDx12;
    State::Instance().currentD3D12Device = _dx12Device;
    State::Instance().currentCommandQueue = _dx12Queue;
    State::Instance().screenWidth = static_cast<float>(_width);
    State::Instance().screenHeight = static_cast<float>(_height);

    if (!CreateFGSwapChain(_width, _height))
    {
        ShutdownLocked();
        return false;
    }

    if (!InitTransferResources(_d3d9Device, _width, _height))
    {
        LOG_ERROR("Dx9wDx12: failed to initialize frame transfer resources");
        ShutdownLocked();
        return false;
    }

    LOG_INFO("Dx9wDx12Bridge initialized ({}x{}, ex={}, sharedGpu={})", _width, _height,
             _isD3D9Ex, _useSharedGpuPath);
    return true;
}

bool Dx9wDx12Bridge::CreateFGSwapChain(UINT width, UINT height)
{
    IDXGIFactory2* factory2 = nullptr;
    auto createFactory2 = DxgiProxy::CreateDxgiFactory2_Hooked();
    if (createFactory2 == nullptr)
        createFactory2 = DxgiProxy::CreateDxgiFactory2_();

    HRESULT hr = (createFactory2 != nullptr) ? createFactory2(0, __uuidof(IDXGIFactory2), &factory2)
                                             : ::CreateDXGIFactory2(0, IID_PPV_ARGS(&factory2));
    if (FAILED(hr) || factory2 == nullptr)
        return false;

    if (!Config::Instance()->DxgiFactoryWrapping.value_or_default())
        DxgiFactoryHooks::HookToFactory(factory2, false);

    DXGI_SWAP_CHAIN_DESC1 fgDesc {};
    fgDesc.Width = width;
    fgDesc.Height = height;
    fgDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    fgDesc.Stereo = FALSE;
    fgDesc.SampleDesc.Count = 1;
    fgDesc.SampleDesc.Quality = 0;
    fgDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    fgDesc.BufferCount = 3;
    fgDesc.Scaling = DXGI_SCALING_STRETCH;
    fgDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    fgDesc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    fgDesc.Flags = _tearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;

    DXGI_SWAP_CHAIN_FULLSCREEN_DESC fsDesc {};
    fsDesc.Windowed = TRUE;

    IDXGISwapChain1* sc1 = nullptr;
    {
        DxgiFactoryHooks::ScopedSkipFGSCCreation skipFGSCCreation {};
        hr = FGHooks::CreateSwapChainForHwnd(factory2, _dx12Queue, _gameHwnd, &fgDesc, &fsDesc, nullptr, &sc1);
        _fgSwapChainIsRealFG = SUCCEEDED(hr) && sc1 != nullptr;
    }

    if (FAILED(hr) || sc1 == nullptr)
    {
        _fgSwapChainIsRealFG = false;
        LOG_WARN("Dx9wDx12: FG swapchain creation failed ({:X}), creating plain DX12 swapchain", (UINT) hr);
        DxgiFactoryHooks::ScopedSkipFGSCCreation skipFGSCCreation {};
        ScopedSkipParentWrapping skipParentWrapping {};
        hr = factory2->CreateSwapChainForHwnd(_dx12Queue, _gameHwnd, &fgDesc, &fsDesc, nullptr, &sc1);
    }

    factory2->Release();

    if (FAILED(hr) || sc1 == nullptr)
    {
        LOG_ERROR("Dx9wDx12: CreateSwapChainForHwnd failed: {:X}", (UINT) hr);
        return false;
    }

    hr = sc1->QueryInterface(IID_PPV_ARGS(&_fgSwapChain));
    sc1->Release();
    if (FAILED(hr) || _fgSwapChain == nullptr)
    {
        SafeRelease(_fgSwapChain);
        return false;
    }

    _fgSwapChain->GetDesc(&State::Instance().currentSwapchainDesc);
    State::Instance().currentSwapchainDesc.OutputWindow = _gameHwnd;
    State::Instance().currentFGSwapchain = _fgSwapChain;
    State::Instance().currentSwapchain = _fgSwapChain;
    State::Instance().SCAllowTearing = _tearingSupported;

    if (!_fgSwapChainIsRealFG)
        FGHooks::SetDx12InteropPresentSC(_fgSwapChain, _gameHwnd);

    _fg = State::Instance().currentFG;
    return true;
}

bool Dx9wDx12Bridge::InitTransferResources(IDirect3DDevice9* d3d9Device, UINT width, UINT height)
{
    if (_dx12Device == nullptr || _dx12Queue == nullptr || d3d9Device == nullptr)
        return false;

    for (UINT i = 0; i < kUploadSlots; ++i)
    {
        if (_copyAllocators[i] == nullptr &&
            FAILED(_dx12Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&_copyAllocators[i]))))
            return false;

        if (_copyLists[i] == nullptr)
        {
            if (FAILED(_dx12Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, _copyAllocators[i], nullptr,
                                                      IID_PPV_ARGS(&_copyLists[i]))))
                return false;
            _copyLists[i]->Close();
        }
    }

    if (_copyFence == nullptr &&
        FAILED(_dx12Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&_copyFence))))
        return false;

    if (_copyFenceEvent == nullptr)
    {
        _copyFenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (_copyFenceEvent == nullptr)
            return false;
    }

    // Match initial backbuffer format when it is already A8R8G8B8 or X8R8G8B8
    _transferFormat = D3DFMT_A8R8G8B8;
    IDirect3DSurface9* bb0 = nullptr;
    if (SUCCEEDED(d3d9Device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb0)) && bb0 != nullptr)
    {
        D3DSURFACE_DESC bbDesc {};
        if (SUCCEEDED(bb0->GetDesc(&bbDesc)) &&
            (bbDesc.Format == D3DFMT_A8R8G8B8 || bbDesc.Format == D3DFMT_X8R8G8B8))
        {
            _transferFormat = bbDesc.Format;
        }
        bb0->Release();
    }

    _useSharedGpuPath = false;
    if (_isD3D9Ex && TryInitSharedGpuPath(d3d9Device, width, height))
    {
        _useSharedGpuPath = true;
        return true;
    }

    return InitUploadRingPath(d3d9Device, width, height);
}

bool Dx9wDx12Bridge::TryInitSharedGpuPath(IDirect3DDevice9* d3d9Device, UINT width, UINT height)
{
    if (!_isD3D9Ex || d3d9Device == nullptr)
        return false;

    HRESULT hr = d3d9Device->CreateTexture(width, height, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT,
                                           &_sharedDx9Tex, &_sharedDx9Handle);
    if (FAILED(hr) || _sharedDx9Tex == nullptr || _sharedDx9Handle == nullptr)
    {
        ReleaseD3D9TransferResources();
        return false;
    }

    hr = _sharedDx9Tex->GetSurfaceLevel(0, &_sharedDx9Surf);
    if (FAILED(hr) || _sharedDx9Surf == nullptr)
    {
        ReleaseD3D9TransferResources();
        return false;
    }

    d3d9Device->CreateQuery(D3DQUERYTYPE_EVENT, &_d3d9EventQuery);

    if (_dx11Device == nullptr)
    {
        HMODULE d3d11Mod = NtdllProxy::LoadLibraryExW_Ldr(L"d3d11.dll", nullptr, 0);
        if (d3d11Mod == nullptr)
        {
            ReleaseD3D9TransferResources();
            return false;
        }

        auto pCreate =
            reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(KernelBaseProxy::GetProcAddress_()(d3d11Mod, "D3D11CreateDevice"));
        if (pCreate == nullptr)
        {
            ReleaseD3D9TransferResources();
            return false;
        }

        // Match the DX12 adapter so shared resource opening succeeds cleanly
        IDXGIAdapter* matchAdapter = nullptr;
        IDXGIFactory1* fac = nullptr;
        if (SUCCEEDED(::CreateDXGIFactory1(IID_PPV_ARGS(&fac))) && fac != nullptr)
        {
            const LUID targetLuid = _dx12Device->GetAdapterLuid();
            IDXGIAdapter1* ad1 = nullptr;
            for (UINT i = 0; fac->EnumAdapters1(i, &ad1) != DXGI_ERROR_NOT_FOUND; ++i)
            {
                DXGI_ADAPTER_DESC1 adDesc {};
                if (SUCCEEDED(ad1->GetDesc1(&adDesc)) && memcmp(&adDesc.AdapterLuid, &targetLuid, sizeof(LUID)) == 0)
                {
                    matchAdapter = ad1;
                    break;
                }
                ad1->Release();
            }
            fac->Release();
        }

        const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
        D3D_FEATURE_LEVEL chosen = D3D_FEATURE_LEVEL_11_0;
        const D3D_DRIVER_TYPE drvType = matchAdapter != nullptr ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE;

        const bool prevSkip = _skipDx11Create;
        _skipDx11Create = true;
        {
            ScopedSkipParentWrapping skipWrap {};
            ScopedCreatingD3DDevice skipDev {};
            hr = pCreate(matchAdapter, drvType, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &_dx11Device, &chosen,
                         &_dx11Context);
        }
        _skipDx11Create = prevSkip;

        if (matchAdapter != nullptr)
            matchAdapter->Release();

        if (FAILED(hr) || _dx11Device == nullptr || _dx11Context == nullptr)
        {
            SafeRelease(_dx11Context);
            SafeRelease(_dx11Device);
            ReleaseD3D9TransferResources();
            return false;
        }

        if (FAILED(_dx11Device->QueryInterface(IID_PPV_ARGS(&_dx11Device5))) ||
            FAILED(_dx11Context->QueryInterface(IID_PPV_ARGS(&_dx11Context4))))
        {
            SafeRelease(_dx11Context4);
            SafeRelease(_dx11Device5);
            SafeRelease(_dx11Context);
            SafeRelease(_dx11Device);
            ReleaseD3D9TransferResources();
            return false;
        }

        if (FAILED(_dx11Device5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&_dx11Fence))) ||
            FAILED(_dx11Fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &_sharedFenceHandle)) ||
            FAILED(_dx12Device->OpenSharedHandle(_sharedFenceHandle, IID_PPV_ARGS(&_dx12SharedFence))))
        {
            SafeRelease(_dx12SharedFence);
            SafeCloseHandle(_sharedFenceHandle);
            SafeRelease(_dx11Fence);
            SafeRelease(_dx11Context4);
            SafeRelease(_dx11Device5);
            SafeRelease(_dx11Context);
            SafeRelease(_dx11Device);
            ReleaseD3D9TransferResources();
            return false;
        }
    }

    hr = _dx11Device->OpenSharedResource(_sharedDx9Handle, IID_PPV_ARGS(&_openedDx11FromDx9));
    if (FAILED(hr) || _openedDx11FromDx9 == nullptr)
    {
        ReleaseD3D9TransferResources();
        return false;
    }

    D3D11_TEXTURE2D_DESC td {};
    _openedDx11FromDx9->GetDesc(&td);
    td.Usage = D3D11_USAGE_DEFAULT;
    td.CPUAccessFlags = 0;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.SampleDesc.Count = 1;
    td.SampleDesc.Quality = 0;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

    hr = _dx11Device->CreateTexture2D(&td, nullptr, &_ntSharedDx11Tex);
    if (FAILED(hr) || _ntSharedDx11Tex == nullptr)
    {
        ReleaseD3D9TransferResources();
        return false;
    }

    IDXGIResource1* res1 = nullptr;
    hr = _ntSharedDx11Tex->QueryInterface(IID_PPV_ARGS(&res1));
    if (SUCCEEDED(hr) && res1 != nullptr)
    {
        hr = res1->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ, nullptr, &_ntSharedTexHandle);
        res1->Release();
    }
    if (FAILED(hr) || _ntSharedTexHandle == nullptr)
    {
        ReleaseD3D9TransferResources();
        return false;
    }

    hr = _dx12Device->OpenSharedHandle(_ntSharedTexHandle, IID_PPV_ARGS(&_openedDx12SharedTex));
    if (FAILED(hr) || _openedDx12SharedTex == nullptr)
    {
        ReleaseD3D9TransferResources();
        return false;
    }

    return true;
}

bool Dx9wDx12Bridge::InitUploadRingPath(IDirect3DDevice9* d3d9Device, UINT width, UINT height)
{
    if (d3d9Device == nullptr || _dx12Device == nullptr)
        return false;

    HRESULT hr = d3d9Device->CreateRenderTarget(width, height, _transferFormat, D3DMULTISAMPLE_NONE, 0, FALSE,
                                                &_stagingRtSurface, nullptr);
    if (FAILED(hr) || _stagingRtSurface == nullptr)
    {
        _transferFormat = D3DFMT_A8R8G8B8;
        hr = d3d9Device->CreateRenderTarget(width, height, _transferFormat, D3DMULTISAMPLE_NONE, 0, FALSE,
                                            &_stagingRtSurface, nullptr);
        if (FAILED(hr) || _stagingRtSurface == nullptr)
            return false;
    }

    hr = d3d9Device->CreateOffscreenPlainSurface(width, height, _transferFormat, D3DPOOL_SYSTEMMEM, &_sysMemSurface,
                                                 nullptr);
    if (FAILED(hr) || _sysMemSurface == nullptr)
    {
        SafeRelease(_stagingRtSurface);
        return false;
    }

    D3D12_RESOURCE_DESC texDesc {};
    texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texDesc.Width = width;
    texDesc.Height = height;
    texDesc.DepthOrArraySize = 1;
    texDesc.MipLevels = 1;
    texDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    texDesc.SampleDesc.Count = 1;
    texDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

    SIZE_T rowSize = 0;
    _dx12Device->GetCopyableFootprints(&texDesc, 0, 1, 0, &_uploadFootprint, &_numRows, &rowSize, &_uploadBufferSize);
    _rowSizeInBytes = static_cast<UINT>(rowSize);

    D3D12_HEAP_PROPERTIES heap {};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;

    D3D12_RESOURCE_DESC bufDesc {};
    bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufDesc.Width = _uploadBufferSize;
    bufDesc.Height = 1;
    bufDesc.DepthOrArraySize = 1;
    bufDesc.MipLevels = 1;
    bufDesc.Format = DXGI_FORMAT_UNKNOWN;
    bufDesc.SampleDesc.Count = 1;
    bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    for (UINT i = 0; i < kUploadSlots; ++i)
    {
        if (_uploadBuffers[i] == nullptr)
        {
            hr = _dx12Device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bufDesc,
                                                      D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                      IID_PPV_ARGS(&_uploadBuffers[i]));
            if (FAILED(hr) || _uploadBuffers[i] == nullptr)
                return false;

            const D3D12_RANGE readRange { 0, 0 };
            if (FAILED(_uploadBuffers[i]->Map(0, &readRange, &_mappedUpload[i])) || _mappedUpload[i] == nullptr)
                return false;
        }
        _slotFenceValues[i] = 0;
    }

    return true;
}

bool Dx9wDx12Bridge::CopyViaSharedGpu(IDirect3DDevice9* d3d9Device, IDirect3DSurface9* backBuffer)
{
    if (!_useSharedGpuPath || d3d9Device == nullptr || backBuffer == nullptr || _sharedDx9Surf == nullptr ||
        _openedDx12SharedTex == nullptr || _fgSwapChain == nullptr)
        return false;

    if (FAILED(d3d9Device->StretchRect(backBuffer, nullptr, _sharedDx9Surf, nullptr, D3DTEXF_NONE)))
        return false;

    if (_d3d9EventQuery != nullptr)
    {
        _d3d9EventQuery->Issue(D3DISSUE_END);
        _d3d9EventQuery->GetData(nullptr, 0, D3DGETDATA_FLUSH);
    }

    const UINT slot = _slot;
    if (!WaitForDx12FenceValue(_slotFenceValues[slot]))
        return false;

    _dx11Context4->CopyResource(_ntSharedDx11Tex, _openedDx11FromDx9);
    const UINT64 sharedVal = _sharedFenceValue++;
    if (FAILED(_dx11Context4->Signal(_dx11Fence, sharedVal)))
        return false;
    _dx11Context4->Flush();

    if (FAILED(_dx12Queue->Wait(_dx12SharedFence, sharedVal)))
        return false;

    auto* alloc = _copyAllocators[slot];
    auto* list = _copyLists[slot];
    if (FAILED(alloc->Reset()) || FAILED(list->Reset(alloc, nullptr)))
        return false;

    const UINT fgIdx = _fgSwapChain->GetCurrentBackBufferIndex();
    ID3D12Resource* fgBackBuffer = nullptr;
    if (FAILED(_fgSwapChain->GetBuffer(fgIdx, IID_PPV_ARGS(&fgBackBuffer))) || fgBackBuffer == nullptr)
    {
        list->Close();
        return false;
    }

    TransitionDx12Resource(list, _openedDx12SharedTex, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    TransitionDx12Resource(list, fgBackBuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyResource(fgBackBuffer, _openedDx12SharedTex);
    TransitionDx12Resource(list, fgBackBuffer, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
    TransitionDx12Resource(list, _openedDx12SharedTex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    fgBackBuffer->Release();

    // NODIX r136: the game's depth goes in the same list (and the same slot) as the picture.
    const bool depthSent = _depthFresh && RecordDepth(list, slot);

    if (FAILED(list->Close()))
        return false;

    ID3D12CommandList* cmdLists[] = { list };
    _dx12Queue->ExecuteCommandLists(1, cmdLists);
    const UINT64 fenceVal = ++_copyFenceValue;
    if (FAILED(_dx12Queue->Signal(_copyFence, fenceVal)))
        return false;
    _slotFenceValues[slot] = fenceVal;
    if (depthSent)
        SuperMotionSetBridgeDepth(_depthTex[slot], _depthW, _depthH, _depth.Inverted());

    WaitForFgPresentQueue();
    _slot = (_slot + 1) % kUploadSlots;
    return true;
}

bool Dx9wDx12Bridge::CopyViaUploadRing(IDirect3DDevice9* d3d9Device, IDirect3DSurface9* backBuffer)
{
    if (d3d9Device == nullptr || backBuffer == nullptr || _sysMemSurface == nullptr || _fgSwapChain == nullptr)
        return false;

    D3DSURFACE_DESC bbDesc {};
    if (FAILED(backBuffer->GetDesc(&bbDesc)))
        return false;

    IDirect3DSurface9* srcSurf = backBuffer;
    if (bbDesc.MultiSampleType != D3DMULTISAMPLE_NONE || bbDesc.Format != _transferFormat || bbDesc.Width != _width ||
        bbDesc.Height != _height)
    {
        if (_stagingRtSurface == nullptr)
            return false;
        if (FAILED(d3d9Device->StretchRect(backBuffer, nullptr, _stagingRtSurface, nullptr, D3DTEXF_NONE)))
            return false;
        srcSurf = _stagingRtSurface;
    }

    if (FAILED(d3d9Device->GetRenderTargetData(srcSurf, _sysMemSurface)))
        return false;

    const UINT slot = _slot;
    if (!WaitForDx12FenceValue(_slotFenceValues[slot]))
        return false;

    if (_mappedUpload[slot] == nullptr || _copyAllocators[slot] == nullptr || _copyLists[slot] == nullptr)
        return false;

    // NODIX r136: the game's depth read back now and its rows copied on another thread while the picture's are copied
    // here (the depth's copy then costs the game's thread nothing but the wait, if any, below).
    Dx9DepthCapture::Locked depthRows {};
    std::future<void> depthCopy;
    if (_depthFresh && _depth.LockRead(depthRows))
    {
        if (EnsureDepthRing(depthRows.w, depthRows.h) && _depthMapped[slot] != nullptr)
        {
            auto* dst = static_cast<BYTE*>(_depthMapped[slot]) + _depthFootprint.Offset;
            const UINT dstPitch = _depthFootprint.Footprint.RowPitch;
            depthCopy = std::async(std::launch::async,
                                   [dst, dstPitch, rows = depthRows]
                                   {
                                       const UINT rowBytes = (std::min)(rows.w * 2u, (std::min)(dstPitch, rows.pitch));
                                       for (UINT y = 0; y < rows.h; ++y)
                                           memcpy(dst + static_cast<size_t>(y) * dstPitch,
                                                  rows.bits + static_cast<size_t>(y) * rows.pitch, rowBytes);
                                   });
        }
        else
        {
            _depth.UnlockRead(depthRows);
            depthRows = {};
        }
    }
    auto finishDepth = [&]() -> bool
    {
        if (depthRows.bits == nullptr)
            return false;
        LARGE_INTEGER f {}, t0 {}, t1 {};
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&t0);
        const bool copied = depthCopy.valid();
        if (copied)
            depthCopy.wait();
        QueryPerformanceCounter(&t1);
        _depth.AddCopyMs(1000.0 * static_cast<double>(t1.QuadPart - t0.QuadPart) / static_cast<double>(f.QuadPart));
        _depth.UnlockRead(depthRows);
        depthRows = {};
        return copied;
    };

    D3DLOCKED_RECT lr {};
    if (FAILED(_sysMemSurface->LockRect(&lr, nullptr, D3DLOCK_READONLY)) || lr.pBits == nullptr)
    {
        finishDepth();
        return false;
    }

    const UINT dstPitch = _uploadFootprint.Footprint.RowPitch;
    const UINT srcPitch = static_cast<UINT>(lr.Pitch);
    const UINT copyBytes = (std::min)(_rowSizeInBytes, (std::min)(dstPitch, srcPitch));
    const UINT rows = (std::min)(_numRows, _height);

    const auto* srcBytes = static_cast<const BYTE*>(lr.pBits);
    auto* dstBytes = static_cast<BYTE*>(_mappedUpload[slot]) + _uploadFootprint.Offset;

    if (dstPitch == srcPitch && dstPitch == copyBytes)
    {
        memcpy(dstBytes, srcBytes, static_cast<size_t>(copyBytes) * rows);
    }
    else
    {
        for (UINT y = 0; y < rows; ++y)
            memcpy(dstBytes + static_cast<size_t>(y) * dstPitch, srcBytes + static_cast<size_t>(y) * srcPitch,
                   copyBytes);
    }

    _sysMemSurface->UnlockRect();
    const bool depthRowsReady = finishDepth();

    auto* alloc = _copyAllocators[slot];
    auto* list = _copyLists[slot];
    if (FAILED(alloc->Reset()) || FAILED(list->Reset(alloc, nullptr)))
        return false;

    const UINT fgIdx = _fgSwapChain->GetCurrentBackBufferIndex();
    ID3D12Resource* fgBackBuffer = nullptr;
    if (FAILED(_fgSwapChain->GetBuffer(fgIdx, IID_PPV_ARGS(&fgBackBuffer))) || fgBackBuffer == nullptr)
    {
        list->Close();
        return false;
    }

    TransitionDx12Resource(list, fgBackBuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);

    D3D12_TEXTURE_COPY_LOCATION dstLoc {};
    dstLoc.pResource = fgBackBuffer;
    dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dstLoc.SubresourceIndex = 0;

    D3D12_TEXTURE_COPY_LOCATION srcLoc {};
    srcLoc.pResource = _uploadBuffers[slot];
    srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    srcLoc.PlacedFootprint = _uploadFootprint;

    list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);

    TransitionDx12Resource(list, fgBackBuffer, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
    fgBackBuffer->Release();

    // NODIX r136: the game's depth goes in the same list (and the same slot) as the picture.
    const bool depthSent = depthRowsReady && RecordDepthCopy(list, slot);

    if (FAILED(list->Close()))
        return false;

    ID3D12CommandList* cmdLists[] = { list };
    _dx12Queue->ExecuteCommandLists(1, cmdLists);
    const UINT64 fenceVal = ++_copyFenceValue;
    if (FAILED(_dx12Queue->Signal(_copyFence, fenceVal)))
        return false;
    _slotFenceValues[slot] = fenceVal;
    if (depthSent)
        SuperMotionSetBridgeDepth(_depthTex[slot], _depthW, _depthH, _depth.Inverted());

    WaitForFgPresentQueue();
    _slot = (_slot + 1) % kUploadSlots;
    return true;
}

bool Dx9wDx12Bridge::OnPresent(IDirect3DDevice9* d3d9Device)
{
    std::lock_guard<std::mutex> lock(_mutex);

    if (d3d9Device == nullptr || _fgSwapChain == nullptr || State::Instance().isShuttingDown)
        return false;

    if (_fg == nullptr)
        _fg = State::Instance().currentFG;

    if (State::Instance().currentSwapchain == _fgSwapChain)
    {
        State::Instance().frameCount++;

        const double now = Util::MillisecondsNow();
        if (_lastFrameTimeMs > 0.0)
        {
            const double dt = now - _lastFrameTimeMs;
            State::Instance().presentFrameTime = dt;
            if (!_fg || !_fg->IsActive() || _fg->IsPaused())
                State::Instance().lastFGFrameTime = dt;
        }
        _lastFrameTimeMs = now;
    }

    // NODIX r136: the frame's depth (read at its last clear or here), and what Super Motion no longer reads let go of.
    ++_presents;
    _depthFresh = _depth.IsActive() && _depth.FinishFrame();
    for (auto it = _depthRetired.begin(); it != _depthRetired.end();)
    {
        if (it->second <= _presents)
        {
            it->first->Release();
            it = _depthRetired.erase(it);
        }
        else
            ++it;
    }

    IDirect3DSurface9* backBuffer = nullptr;
    bool copied = false;
    if (SUCCEEDED(d3d9Device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer)) && backBuffer != nullptr)
    {
        if (_useSharedGpuPath)
        {
            copied = CopyViaSharedGpu(d3d9Device, backBuffer);
            if (!copied)
            {
                LOG_WARN("Dx9wDx12: shared GPU transfer failed, falling back to universal upload ring");
                ReleaseD3D9TransferResources();
                _useSharedGpuPath = false;
                if (InitUploadRingPath(d3d9Device, _width, _height))
                    copied = CopyViaUploadRing(d3d9Device, backBuffer);
            }
        }
        else
        {
            copied = CopyViaUploadRing(d3d9Device, backBuffer);
        }
        backBuffer->Release();
    }

    const UINT syncInterval = (_presentationInterval == D3DPRESENT_INTERVAL_IMMEDIATE || _presentationInterval == 0x80000000u)
                                  ? 0u
                                  : 1u;
    const UINT flags =
        (syncInterval == 0 && _tearingSupported) ? ValidPresentFlagsForSwapchain(_fgSwapChain, syncInterval, DXGI_PRESENT_ALLOW_TEARING) : 0u;

    const bool fgHookedPresenter =
        State::Instance().currentFGSwapchain == _fgSwapChain && !FGHooks::IsDx12InteropPresentSC(_fgSwapChain);
    if (!fgHookedPresenter)
        MenuOverlayDx::Present(_fgSwapChain, syncInterval, flags, nullptr, _dx12Queue, _gameHwnd, false);

    HRESULT hr = _fgSwapChain->Present(syncInterval, flags);
    if (FAILED(hr) && (flags & DXGI_PRESENT_ALLOW_TEARING) != 0)
        hr = _fgSwapChain->Present(syncInterval, flags & ~DXGI_PRESENT_ALLOW_TEARING);

    return copied && SUCCEEDED(hr);
}

void Dx9wDx12Bridge::OnBeforeReset()
{
    std::lock_guard<std::mutex> lock(_mutex);

    WaitForDx12CopyIdle();
    MenuOverlayDx::CleanupRenderTarget(true, _gameHwnd);
    ReleaseD3D9TransferResources();
}

bool Dx9wDx12Bridge::OnAfterReset(IDirect3DDevice9* d3d9Device, UINT newWidth, UINT newHeight, UINT presentationInterval)
{
    std::lock_guard<std::mutex> lock(_mutex);

    if (d3d9Device == nullptr || newWidth == 0 || newHeight == 0)
        return false;

    _width = newWidth;
    _height = newHeight;
    _presentationInterval = presentationInterval;

    WaitForDx12CopyIdle();

    for (UINT i = 0; i < kUploadSlots; ++i)
    {
        if (_uploadBuffers[i] != nullptr)
        {
            _uploadBuffers[i]->Unmap(0, nullptr);
            _mappedUpload[i] = nullptr;
        }
        SafeRelease(_uploadBuffers[i]);
        _slotFenceValues[i] = 0;
    }

    if (_fgSwapChain != nullptr)
    {
        DXGI_SWAP_CHAIN_DESC1 scDesc {};
        UINT curFlags = _tearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
        if (SUCCEEDED(_fgSwapChain->GetDesc1(&scDesc)))
            curFlags = scDesc.Flags;

        if (_fg != nullptr && _fg->IsActive())
        {
            State::Instance().fgChanged = true;
            _fg->UpdateTarget();
            _fg->Deactivate();
        }

        const HRESULT rhr = _fgSwapChain->ResizeBuffers(0, _width, _height, DXGI_FORMAT_B8G8R8A8_UNORM, curFlags);
        if (FAILED(rhr))
            LOG_WARN("Dx9wDx12: ResizeBuffers failed: {:X}", (UINT) rhr);
    }

    State::Instance().screenWidth = static_cast<float>(_width);
    State::Instance().screenHeight = static_cast<float>(_height);
    State::Instance().scChanged = true;

    return InitTransferResources(d3d9Device, _width, _height);
}

void Dx9wDx12Bridge::ReleaseD3D9TransferResources()
{
    SafeRelease(_openedDx12SharedTex);
    SafeCloseHandle(_ntSharedTexHandle);
    SafeRelease(_ntSharedDx11Tex);
    SafeRelease(_openedDx11FromDx9);
    SafeRelease(_d3d9EventQuery);
    SafeRelease(_sharedDx9Surf);
    SafeRelease(_sharedDx9Tex);
    _sharedDx9Handle = nullptr;

    SafeRelease(_sysMemSurface);
    SafeRelease(_stagingRtSurface);
}

void Dx9wDx12Bridge::ReleaseAllTransferResources()
{
    WaitForDx12CopyIdle();
    ReleaseD3D9TransferResources();

    for (UINT i = 0; i < kUploadSlots; ++i)
    {
        if (_uploadBuffers[i] != nullptr)
        {
            _uploadBuffers[i]->Unmap(0, nullptr);
            _mappedUpload[i] = nullptr;
        }
        SafeRelease(_uploadBuffers[i]);
        SafeRelease(_copyLists[i]);
        SafeRelease(_copyAllocators[i]);
        _slotFenceValues[i] = 0;
    }

    SafeRelease(_dx12SharedFence);
    SafeCloseHandle(_sharedFenceHandle);
    SafeRelease(_dx11Fence);
    SafeRelease(_dx11Context4);
    SafeRelease(_dx11Device5);
    SafeRelease(_dx11Context);
    SafeRelease(_dx11Device);

    ReleaseDepthRing(true);
    for (auto& [tex, when] : _depthRetired)
        tex->Release();
    _depthRetired.clear();

    SafeRelease(_copyFence);
    SafeCloseHandle(_copyFenceEvent);
}

bool Dx9wDx12Bridge::EnsureDepthRing(UINT width, UINT height)
{
    if (_depthTex[0] != nullptr && _depthW == width && _depthH == height)
        return true;
    if (_dx12Device == nullptr || width == 0 || height == 0)
        return false;

    WaitForDx12CopyIdle();
    ReleaseDepthRing(false);

    D3D12_RESOURCE_DESC texDesc {};
    texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texDesc.Width = width;
    texDesc.Height = height;
    texDesc.DepthOrArraySize = 1;
    texDesc.MipLevels = 1;
    texDesc.Format = DXGI_FORMAT_R16_FLOAT; // (1 - z, from dx9_depth.cpp)
    texDesc.SampleDesc.Count = 1;
    texDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

    UINT rows = 0;
    UINT64 rowSize = 0, total = 0;
    _dx12Device->GetCopyableFootprints(&texDesc, 0, 1, 0, &_depthFootprint, &rows, &rowSize, &total);

    D3D12_HEAP_PROPERTIES upHeap {};
    upHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_HEAP_PROPERTIES texHeap {};
    texHeap.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC bufDesc {};
    bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufDesc.Width = total;
    bufDesc.Height = 1;
    bufDesc.DepthOrArraySize = 1;
    bufDesc.MipLevels = 1;
    bufDesc.Format = DXGI_FORMAT_UNKNOWN;
    bufDesc.SampleDesc.Count = 1;
    bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    for (UINT i = 0; i < kUploadSlots; ++i)
    {
        const D3D12_RANGE none { 0, 0 };
        if (FAILED(_dx12Device->CreateCommittedResource(&upHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
                                                        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                        IID_PPV_ARGS(&_depthUpload[i]))) ||
            FAILED(_depthUpload[i]->Map(0, &none, &_depthMapped[i])) ||
            FAILED(_dx12Device->CreateCommittedResource(&texHeap, D3D12_HEAP_FLAG_NONE, &texDesc,
                                                        D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                        IID_PPV_ARGS(&_depthTex[i]))))
        {
            LOG_ERROR("Dx9wDx12: no room for the game's depth ({}x{})", width, height);
            ReleaseDepthRing(true);
            return false;
        }
        _depthTex[i]->SetName(L"NODIX DX9 game depth");
    }

    _depthW = width;
    _depthH = height;
    LOG_INFO("Dx9wDx12: the game's depth goes to Super Motion at {}x{}", width, height);
    return true;
}

void Dx9wDx12Bridge::ReleaseDepthRing(bool now)
{
    for (UINT i = 0; i < kUploadSlots; ++i)
    {
        if (_depthUpload[i] != nullptr && _depthMapped[i] != nullptr)
            _depthUpload[i]->Unmap(0, nullptr);
        _depthMapped[i] = nullptr;
        SafeRelease(_depthUpload[i]);
        if (_depthTex[i] != nullptr)
        {
            if (now)
                _depthTex[i]->Release();
            else
                _depthRetired.emplace_back(_depthTex[i], _presents + 8);
            _depthTex[i] = nullptr;
        }
    }
    _depthW = _depthH = 0;
}

bool Dx9wDx12Bridge::RecordDepth(ID3D12GraphicsCommandList* list, UINT slot)
{
    if (list == nullptr || slot >= kUploadSlots)
        return false;

    bool written = false;
    _depth.Readback(
        [&](const BYTE* bits, UINT pitch, UINT w, UINT h)
        {
            if (!EnsureDepthRing(w, h) || _depthMapped[slot] == nullptr)
                return;
            auto* dst = static_cast<BYTE*>(_depthMapped[slot]) + _depthFootprint.Offset;
            const UINT dstPitch = _depthFootprint.Footprint.RowPitch;
            const UINT rowBytes = (std::min)(w * 2u, (std::min)(dstPitch, pitch));
            for (UINT y = 0; y < h; ++y)
                memcpy(dst + static_cast<size_t>(y) * dstPitch, bits + static_cast<size_t>(y) * pitch, rowBytes);
            written = true;
        });
    if (!written)
        return false;
    return RecordDepthCopy(list, slot);
}

bool Dx9wDx12Bridge::RecordDepthCopy(ID3D12GraphicsCommandList* list, UINT slot)
{
    if (list == nullptr || slot >= kUploadSlots || _depthTex[slot] == nullptr || _depthUpload[slot] == nullptr)
        return false;
    TransitionDx12Resource(list, _depthTex[slot], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION dst {};
    dst.pResource = _depthTex[slot];
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION src {};
    src.pResource = _depthUpload[slot];
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint = _depthFootprint;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    TransitionDx12Resource(list, _depthTex[slot], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    return true;
}

void Dx9wDx12Bridge::Shutdown()
{
    std::lock_guard<std::mutex> lock(_mutex);
    ShutdownLocked();
}

void Dx9wDx12Bridge::ShutdownLocked()
{
    if (_d3d9Device == nullptr && _fgSwapChain == nullptr && _dx12Device == nullptr)
        return;

    MenuOverlayDx::CleanupRenderTarget(true, _gameHwnd);
    _depth.End(); // NODIX r136 (before the device goes)
    ReleaseAllTransferResources();

    if (_fgSwapChain != nullptr)
    {
        FGHooks::ClearDx12InteropPresentSC(_fgSwapChain);
        if (State::Instance().currentFGSwapchain == _fgSwapChain)
            State::Instance().currentFGSwapchain = nullptr;
        if (State::Instance().currentSwapchain == _fgSwapChain)
            State::Instance().currentSwapchain = nullptr;

        auto* fg = State::Instance().currentFG;
        if (fg != nullptr && fg->SwapchainContext() != nullptr)
        {
            fg->Deactivate();
            fg->ReleaseSwapchain(_gameHwnd);
        }

        SafeRelease(_fgSwapChain);
    }

    if (State::Instance().swapchainInteropApi == SwapchainInteropApi::Dx9wDx12)
        State::Instance().swapchainInteropApi = SwapchainInteropApi::None;

    // NODIX r139: the API this bridge claimed goes with it - a game that turns out to present through DXGI after a
    // short-lived D3D9 device is shown (and handled) as what it is. A DX9 game's next device sets it again.
    if (State::Instance().api == API::DX9)
        State::Instance().api = API::NotSelected;

    SafeRelease(_dx12Queue);
    SafeRelease(_dx12Device);
    _isD3D9Ex = false;
    _d3d9Device = nullptr;
    _fg = nullptr;
}

bool Dx9wDx12Bridge::WaitForDx12FenceValue(UINT64 value)
{
    if (value == 0 || _copyFence == nullptr)
        return true;

    if (_copyFence->GetCompletedValue() >= value)
        return true;

    if (_copyFenceEvent == nullptr || FAILED(_copyFence->SetEventOnCompletion(value, _copyFenceEvent)))
        return false;

    return WaitForSingleObject(_copyFenceEvent, 5000) == WAIT_OBJECT_0;
}

bool Dx9wDx12Bridge::WaitForDx12CopyIdle()
{
    UINT64 maxVal = _copyFenceValue;
    for (UINT i = 0; i < kUploadSlots; ++i)
        maxVal = (std::max)(maxVal, _slotFenceValues[i]);
    return WaitForDx12FenceValue(maxVal);
}

void Dx9wDx12Bridge::WaitForFgPresentQueue()
{
    if (_copyFence == nullptr || _copyFenceValue == 0)
        return;

    auto* presentQueue = _fg != nullptr ? _fg->GetCommandQueue() : nullptr;
    if (presentQueue != nullptr && presentQueue != _dx12Queue)
        presentQueue->Wait(_copyFence, _copyFenceValue);
}
