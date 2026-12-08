#include "pch.h"
#include "dx9_depth.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>

namespace
{
constexpr D3DFORMAT kIntz = static_cast<D3DFORMAT>(MAKEFOURCC('I', 'N', 'T', 'Z'));
constexpr uint32_t kMinDraws = 8; // fewer draws on a depth than this: not the scene's

std::atomic<Dx9DepthCapture*> g_active { nullptr };

// {5E1D7A2C-3B44-4F0D-9C61-2A8E7F13B9D4}: on our candidate textures, released by d3d9 when the texture goes.
constexpr GUID kGoneGuid = { 0x5e1d7a2c, 0x3b44, 0x4f0d, { 0x9c, 0x61, 0x2a, 0x8e, 0x7f, 0x13, 0xb9, 0xd4 } };

class GoneNotice final : public IUnknown
{
  public:
    explicit GoneNotice(IDirect3DSurface9* key) : _key(key) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
    {
        if (ppv == nullptr)
            return E_POINTER;
        if (riid == IID_IUnknown)
        {
            *ppv = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++_ref; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG r = --_ref;
        if (r == 0)
        {
            if (auto* d = Dx9DepthCapture::Active())
                d->Forget(_key);
            delete this;
        }
        return r;
    }

  private:
    std::atomic<ULONG> _ref { 1 };
    IDirect3DSurface9* _key;
};

void Watch(IDirect3DTexture9* tex, IDirect3DSurface9* key)
{
    auto* notice = new GoneNotice(key);
    if (FAILED(tex->SetPrivateData(kGoneGuid, notice, sizeof(IUnknown*), D3DSPD_IUNKNOWN)))
        LOG_WARN("Dx9Depth: SetPrivateData failed, a released depth will be seen only on the next Reset");
    notice->Release(); // (the texture holds it now)
}

template <typename T> void SafeRelease(T*& p)
{
    if (p != nullptr)
    {
        p->Release();
        p = nullptr;
    }
}

struct Internal
{
    bool was;
    Internal() : was(Dx9DepthCapture::t_internal) { Dx9DepthCapture::t_internal = true; }
    ~Internal() { Dx9DepthCapture::t_internal = was; }
};

const char* kVs = R"(
struct O { float4 p : POSITION; float2 uv : TEXCOORD0; };
O main(float4 p : POSITION, float2 uv : TEXCOORD0) { O o; o.p = p; o.uv = uv; return o; }
)";
// c0.x = 1: the game's depth is standard (near 0, far 1) - written as 1 - z, so that what is far, where nearly all of
// it lies (0.99 and up), keeps its precision in 16 bits; the depth handed on is then always "inverted" (near 1).
const char* kPs = R"(
sampler2D d : register(s0);
float4 flip : register(c0);
float4 main(float2 uv : TEXCOORD0) : COLOR0 { float z = tex2D(d, uv).r; z = lerp(z, 1.0 - z, flip.x); return float4(z, z, z, z); }
)";

float HalfToFloat(uint16_t h)
{
    const uint32_t sign = (h & 0x8000u) << 16, exp = (h >> 10) & 0x1Fu, man = h & 0x3FFu;
    uint32_t bits;
    if (exp == 0)
    {
        if (man == 0)
            bits = sign;
        else
        {
            int e = -1;
            uint32_t m = man;
            do
            {
                ++e;
                m <<= 1;
            } while ((m & 0x400u) == 0);
            bits = sign | ((112u - e) << 23) | ((m & 0x3FFu) << 13);
        }
    }
    else if (exp == 31)
        bits = sign | 0x7F800000u | (man << 13);
    else
        bits = sign | ((exp + 112u) << 23) | (man << 13);
    float f;
    memcpy(&f, &bits, sizeof(f));
    return f;
}
} // namespace

thread_local bool Dx9DepthCapture::t_internal = false;

Dx9DepthCapture* Dx9DepthCapture::Active() { return g_active.load(std::memory_order_acquire); }

Dx9DepthCapture::~Dx9DepthCapture() { End(); }

bool Dx9DepthCapture::Begin(IDirect3DDevice9* device, UINT screenW, UINT screenH)
{
    if (device == nullptr || screenW == 0 || screenH == 0)
        return false;

    IDirect3D9* d3d = nullptr;
    D3DDEVICE_CREATION_PARAMETERS cp {};
    D3DDISPLAYMODE mode {};
    bool ok = SUCCEEDED(device->GetDirect3D(&d3d)) && d3d != nullptr && SUCCEEDED(device->GetCreationParameters(&cp));
    if (ok)
    {
        const D3DFORMAT display = SUCCEEDED(d3d->GetAdapterDisplayMode(cp.AdapterOrdinal, &mode)) && mode.Format != D3DFMT_UNKNOWN
                                      ? mode.Format
                                      : D3DFMT_X8R8G8B8;
        const bool intz = SUCCEEDED(d3d->CheckDeviceFormat(cp.AdapterOrdinal, cp.DeviceType, display,
                                                           D3DUSAGE_DEPTHSTENCIL, D3DRTYPE_TEXTURE, kIntz));
        const bool r32f = SUCCEEDED(d3d->CheckDeviceFormat(cp.AdapterOrdinal, cp.DeviceType, display,
                                                           D3DUSAGE_RENDERTARGET, D3DRTYPE_TEXTURE, D3DFMT_R16F));
        if (!intz || !r32f)
        {
            LOG_WARN("Dx9Depth: the card has no {} - the game's depth is not read", !intz ? "INTZ depth texture" : "R16F target");
            ok = false;
        }
    }
    SafeRelease(d3d);
    if (!ok)
        return false;

    D3DCAPS9 caps {};
    _maxRts = SUCCEEDED(device->GetDeviceCaps(&caps)) ? std::clamp<UINT>(caps.NumSimultaneousRTs, 1u, 4u) : 1u;
    _device = device;
    _screenW = screenW;
    _screenH = screenH;
    g_active.store(this, std::memory_order_release);
    LOG_INFO("Dx9Depth: on ({}x{}) - the game's screen-sized depth surfaces become INTZ textures", screenW, screenH);
    return true;
}

void Dx9DepthCapture::End()
{
    if (_device == nullptr)
        return;

    Dx9DepthCapture* self = this;
    g_active.compare_exchange_strong(self, nullptr);
    {
        Internal in;
        SafeRelease(_autoSurface);
        ReleaseTargets();
        SafeRelease(_vs);
        SafeRelease(_ps);
        SafeRelease(_decl);
    }
    std::lock_guard<std::recursive_mutex> lock(_m);
    _cur.store(nullptr);
    _main = nullptr;
    _cands.clear();
    _curOther.store(nullptr);
    _others.clear();
    _device = nullptr;
}

UINT Dx9DepthCapture::HeldObjects() const
{
    UINT n = 0;
    for (const void* p : { static_cast<const void*>(_autoSurface), static_cast<const void*>(_snapTex),
                           static_cast<const void*>(_snapSurf), static_cast<const void*>(_sysSurf),
                           static_cast<const void*>(_vs), static_cast<const void*>(_ps), static_cast<const void*>(_decl) })
        n += p != nullptr ? 1u : 0u;
    return n;
}

bool Dx9DepthCapture::ShouldReplace(UINT w, UINT h, D3DFORMAT fmt, D3DMULTISAMPLE_TYPE ms, HANDLE* shared) const
{
    if (_device == nullptr || shared != nullptr || ms != D3DMULTISAMPLE_NONE)
        return false;
    if (fmt != D3DFMT_D24S8 && fmt != D3DFMT_D24X8 && fmt != D3DFMT_D16 && fmt != D3DFMT_D24X4S4)
        return false;
    // Only what covers the picture: shadow maps and small buffers stay as the game made them.
    return w >= _screenW && h >= _screenH;
}

Dx9DepthCapture::Candidate* Dx9DepthCapture::Register(IDirect3DSurface9* surface, IDirect3DTexture9* texture, UINT w,
                                                       UINT h, bool ours)
{
    std::lock_guard<std::recursive_mutex> lock(_m);
    auto c = std::make_unique<Candidate>();
    c->surface = surface;
    c->texture = texture;
    c->w = w;
    c->h = h;
    c->ours = ours;
    Candidate* raw = c.get();
    _cands[surface] = std::move(c);
    return raw;
}

HRESULT Dx9DepthCapture::CreateReplacement(UINT w, UINT h, IDirect3DSurface9** out)
{
    if (_device == nullptr || out == nullptr)
        return E_FAIL;

    Internal in;
    IDirect3DTexture9* tex = nullptr;
    HRESULT hr = _device->CreateTexture(w, h, 1, D3DUSAGE_DEPTHSTENCIL, kIntz, D3DPOOL_DEFAULT, &tex, nullptr);
    if (FAILED(hr) || tex == nullptr)
        return FAILED(hr) ? hr : E_FAIL;

    IDirect3DSurface9* surf = nullptr;
    hr = tex->GetSurfaceLevel(0, &surf);
    if (FAILED(hr) || surf == nullptr)
    {
        tex->Release();
        return FAILED(hr) ? hr : E_FAIL;
    }

    Register(surf, tex, w, h, true);
    Watch(tex, surf);
    tex->Release(); // (the surface keeps its texture alive: d3d9 counts them together)
    *out = surf;
    ++_replaced;
    LOG_INFO("Dx9Depth: depth surface {}x{} made as INTZ (readable)", w, h);
    return D3D_OK;
}

void Dx9DepthCapture::OnTextureCreated(IDirect3DTexture9* tex, UINT w, UINT h, DWORD usage, D3DFORMAT fmt)
{
    if (_device == nullptr || tex == nullptr || (usage & D3DUSAGE_DEPTHSTENCIL) == 0 || fmt != kIntz)
        return;
    if (w < _screenW || h < _screenH)
        return;

    Internal in;
    IDirect3DSurface9* surf = nullptr;
    if (FAILED(tex->GetSurfaceLevel(0, &surf)) || surf == nullptr)
        return;
    Register(surf, tex, w, h, false);
    Watch(tex, surf);
    surf->Release();
    ++_gameOwn;
    LOG_INFO("Dx9Depth: the game made its own readable depth (INTZ {}x{})", w, h);
}

void Dx9DepthCapture::Forget(IDirect3DSurface9* key)
{
    std::lock_guard<std::recursive_mutex> lock(_m);
    auto it = _cands.find(key);
    if (it == _cands.end())
        return;
    Candidate* c = it->second.get();
    if (_cur.load() == c)
        _cur.store(nullptr);
    if (_main == c)
        _main = nullptr;
    _cands.erase(it);
}

// (the log's: depth surfaces drawn on that could not be read)
static const char* Dx9FormatName(D3DFORMAT f)
{
    switch (f)
    {
    case D3DFMT_D24S8: return "D24S8";
    case D3DFMT_D24X8: return "D24X8";
    case D3DFMT_D16: return "D16";
    case D3DFMT_D32: return "D32";
    case D3DFMT_D24FS8: return "D24FS8";
    case D3DFMT_D16_LOCKABLE: return "D16_LOCKABLE";
    case D3DFMT_D32F_LOCKABLE: return "D32F_LOCKABLE";
    default: return "other";
    }
}

void Dx9DepthCapture::OnSetDepth(IDirect3DSurface9* surface)
{
    std::lock_guard<std::recursive_mutex> lock(_m);
    auto it = surface != nullptr ? _cands.find(surface) : _cands.end();
    _cur.store(it != _cands.end() ? it->second.get() : nullptr, std::memory_order_relaxed);
    Other* other = nullptr;
    if (surface != nullptr && it == _cands.end())
    {
        auto& o = _others[surface];
        if (!o)
        {
            o = std::make_unique<Other>();
            D3DSURFACE_DESC d {};
            if (SUCCEEDED(surface->GetDesc(&d)))
            {
                o->w = d.Width;
                o->h = d.Height;
                o->fmt = d.Format;
                o->ms = d.MultiSampleType;
                o->usage = d.Usage;
            }
        }
        other = o.get();
    }
    _curOther.store(other, std::memory_order_relaxed);
}

void Dx9DepthCapture::OnClear(DWORD flags, float z)
{
    if ((flags & D3DCLEAR_ZBUFFER) == 0 || _device == nullptr)
        return;

    std::lock_guard<std::recursive_mutex> lock(_m);
    Candidate* c = _cur.load(std::memory_order_relaxed);
    if (c == nullptr)
        return;

    const uint32_t seg = c->segDraws.exchange(0, std::memory_order_relaxed);
    const uint32_t segPrims = c->segPrims.exchange(0, std::memory_order_relaxed);
    if (c == _main || _main == nullptr)
        _clearZ = z;
    // (What was drawn on the scene's depth before this clear is more than anything kept so far: kept instead.)
    if (c == _main && seg >= kMinDraws && segPrims > _bestThisFrame && Reading())
    {
        Snapshot(c);
        _bestThisFrame = segPrims;
        ++_snapsAtClear;
    }
    c->frameDraws += seg;
    c->framePrims += segPrims;
}

void Dx9DepthCapture::ReplaceAutoDepth(const D3DPRESENT_PARAMETERS& pp)
{
    if (_device == nullptr || !pp.EnableAutoDepthStencil)
        return;
    if (!ShouldReplace(pp.BackBufferWidth, pp.BackBufferHeight, pp.AutoDepthStencilFormat, pp.MultiSampleType, nullptr))
    {
        LOG_INFO("Dx9Depth: the device's own depth (format {}, multisample {}) is left as it is",
                 static_cast<int>(pp.AutoDepthStencilFormat), static_cast<int>(pp.MultiSampleType));
        return;
    }

    IDirect3DSurface9* surf = nullptr;
    if (FAILED(CreateReplacement(pp.BackBufferWidth, pp.BackBufferHeight, &surf)) || surf == nullptr)
        return;

    {
        Internal in;
        if (FAILED(_device->SetDepthStencilSurface(surf)))
        {
            surf->Release();
            return;
        }
    }
    OnSetDepth(surf);
    SafeRelease(_autoSurface);
    _autoSurface = surf; // (our reference; the device holds its own while it is set)
    LOG_INFO("Dx9Depth: the device's automatic depth replaced by a readable one ({}x{})", pp.BackBufferWidth,
             pp.BackBufferHeight);
}

void Dx9DepthCapture::OnBeforeReset()
{
    if (_device == nullptr)
        return;

    Internal in;
    if (_autoSurface != nullptr)
    {
        IDirect3DSurface9* bound = nullptr;
        if (SUCCEEDED(_device->GetDepthStencilSurface(&bound)) && bound != nullptr)
        {
            if (bound == _autoSurface)
                _device->SetDepthStencilSurface(nullptr);
            bound->Release();
        }
        SafeRelease(_autoSurface);
    }
    ReleaseTargets();

    std::lock_guard<std::recursive_mutex> lock(_m);
    _cur.store(nullptr);
    _main = nullptr;
    _bestThisFrame = 0;
    _snapThisFrame = false;
}

void Dx9DepthCapture::OnAfterReset(const D3DPRESENT_PARAMETERS& pp, UINT screenW, UINT screenH)
{
    if (_device == nullptr)
        return;
    _screenW = screenW;
    _screenH = screenH;
    ReplaceAutoDepth(pp);
}

bool Dx9DepthCapture::EnsureShaders()
{
    if (_vs != nullptr && _ps != nullptr && _decl != nullptr)
        return true;
    if (_shadersFailed)
        return false;

    ID3DBlob* vsBlob = nullptr;
    ID3DBlob* psBlob = nullptr;
    ID3DBlob* err = nullptr;
    HRESULT hr = D3DCompile(kVs, strlen(kVs), "dx9_depth_vs", nullptr, nullptr, "main", "vs_3_0", 0, 0, &vsBlob, &err);
    SafeRelease(err);
    if (SUCCEEDED(hr))
        hr = D3DCompile(kPs, strlen(kPs), "dx9_depth_ps", nullptr, nullptr, "main", "ps_3_0", 0, 0, &psBlob, &err);
    SafeRelease(err);

    if (SUCCEEDED(hr))
        hr = _device->CreateVertexShader(static_cast<const DWORD*>(vsBlob->GetBufferPointer()), &_vs);
    if (SUCCEEDED(hr))
        hr = _device->CreatePixelShader(static_cast<const DWORD*>(psBlob->GetBufferPointer()), &_ps);
    SafeRelease(vsBlob);
    SafeRelease(psBlob);

    if (SUCCEEDED(hr))
    {
        const D3DVERTEXELEMENT9 elements[] = {
            { 0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
            { 0, 16, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 },
            D3DDECL_END(),
        };
        hr = _device->CreateVertexDeclaration(elements, &_decl);
    }

    if (FAILED(hr))
    {
        LOG_ERROR("Dx9Depth: the depth-reading shaders could not be made ({:X}) - the game's depth is not read", (UINT) hr);
        SafeRelease(_vs);
        SafeRelease(_ps);
        SafeRelease(_decl);
        _shadersFailed = true;
        return false;
    }
    return true;
}

bool Dx9DepthCapture::EnsureTargets()
{
    const UINT w = (std::max)(1u, (_screenW + 1) / 2);
    const UINT h = (std::max)(1u, (_screenH + 1) / 2);
    if (_snapTex != nullptr && _snapW == w && _snapH == h)
        return true;

    ReleaseTargets();
    HRESULT hr = _device->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_R16F, D3DPOOL_DEFAULT, &_snapTex, nullptr);
    if (SUCCEEDED(hr))
        hr = _snapTex->GetSurfaceLevel(0, &_snapSurf);
    if (SUCCEEDED(hr))
        hr = _device->CreateOffscreenPlainSurface(w, h, D3DFMT_R16F, D3DPOOL_SYSTEMMEM, &_sysSurf, nullptr);
    if (FAILED(hr))
    {
        LOG_ERROR("Dx9Depth: no R16F target {}x{} ({:X})", w, h, (UINT) hr);
        ReleaseTargets();
        return false;
    }
    _snapW = w;
    _snapH = h;
    return true;
}

void Dx9DepthCapture::ReleaseTargets()
{
    SafeRelease(_sysSurf);
    SafeRelease(_snapSurf);
    SafeRelease(_snapTex);
    _snapW = _snapH = 0;
}

void Dx9DepthCapture::Snapshot(Candidate* c)
{
    if (c == nullptr || c->texture == nullptr || _device == nullptr)
        return;

    Internal in;
    if (!EnsureShaders() || !EnsureTargets())
        return;

    LARGE_INTEGER t0 {}, t1 {};
    QueryPerformanceCounter(&t0);

    // Only what this draw changes is kept and put back (a whole state block each time cost the game's frame rate).
    static constexpr D3DRENDERSTATETYPE kStates[] = {
        D3DRS_ZENABLE,           D3DRS_ZWRITEENABLE,  D3DRS_STENCILENABLE,   D3DRS_ALPHABLENDENABLE,
        D3DRS_ALPHATESTENABLE,   D3DRS_SEPARATEALPHABLENDENABLE,             D3DRS_CULLMODE,
        D3DRS_FILLMODE,          D3DRS_SCISSORTESTENABLE, D3DRS_COLORWRITEENABLE, D3DRS_SRGBWRITEENABLE,
        D3DRS_FOGENABLE,         D3DRS_CLIPPLANEENABLE, D3DRS_MULTISAMPLEANTIALIAS,
    };
    static constexpr DWORD kStateValues[] = {
        D3DZB_FALSE, FALSE, FALSE, FALSE, FALSE, FALSE, D3DCULL_NONE, D3DFILL_SOLID, FALSE, 0xF, FALSE, FALSE, 0, FALSE,
    };
    static constexpr D3DSAMPLERSTATETYPE kSamp[] = {
        D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV, D3DSAMP_MINFILTER, D3DSAMP_MAGFILTER,
        D3DSAMP_MIPFILTER, D3DSAMP_SRGBTEXTURE, D3DSAMP_MAXMIPLEVEL,
    };
    static constexpr DWORD kSampValues[] = {
        D3DTADDRESS_CLAMP, D3DTADDRESS_CLAMP, D3DTEXF_POINT, D3DTEXF_POINT, D3DTEXF_NONE, FALSE, 0,
    };

    DWORD savedStates[std::size(kStates)] = {};
    DWORD savedSamp[std::size(kSamp)] = {};
    for (size_t i = 0; i < std::size(kStates); ++i)
    {
        if (FAILED(_device->GetRenderState(kStates[i], &savedStates[i])))
        {
            static bool told = false;
            if (!told)
            {
                told = true;
                LOG_WARN("Dx9Depth: the device does not say its states (a pure device) - the game's depth is not read");
            }
            return;
        }
    }
    for (size_t i = 0; i < std::size(kSamp); ++i)
        _device->GetSamplerState(0, kSamp[i], &savedSamp[i]);

    IDirect3DSurface9* rts[4] = {};
    for (UINT i = 0; i < _maxRts; ++i)
        _device->GetRenderTarget(i, &rts[i]);
    IDirect3DSurface9* ds = nullptr;
    _device->GetDepthStencilSurface(&ds);
    D3DVIEWPORT9 vp {};
    _device->GetViewport(&vp);
    IDirect3DBaseTexture9* tex0 = nullptr;
    _device->GetTexture(0, &tex0);
    IDirect3DVertexShader9* vs = nullptr;
    _device->GetVertexShader(&vs);
    IDirect3DPixelShader9* ps = nullptr;
    _device->GetPixelShader(&ps);
    IDirect3DVertexDeclaration9* decl = nullptr;
    _device->GetVertexDeclaration(&decl);
    DWORD fvf = 0;
    _device->GetFVF(&fvf);
    IDirect3DVertexBuffer9* vb0 = nullptr;
    UINT vbOffset = 0, vbStride = 0;
    _device->GetStreamSource(0, &vb0, &vbOffset, &vbStride);
    float savedC0[4] = {};
    _device->GetPixelShaderConstantF(0, savedC0, 1);

    // (Outside the game's scene - at its Present - the draw needs one of its own.)
    const bool ownScene = SUCCEEDED(_device->BeginScene());

    _device->SetRenderTarget(0, _snapSurf);
    for (UINT i = 1; i < _maxRts; ++i)
        _device->SetRenderTarget(i, nullptr);
    _device->SetDepthStencilSurface(nullptr);
    for (size_t i = 0; i < std::size(kStates); ++i)
        _device->SetRenderState(kStates[i], kStateValues[i]);
    for (size_t i = 0; i < std::size(kSamp); ++i)
        _device->SetSamplerState(0, kSamp[i], kSampValues[i]);
    _device->SetVertexDeclaration(_decl);
    _device->SetVertexShader(_vs);
    _device->SetPixelShader(_ps);
    _device->SetTexture(0, c->texture);
    _inverted = _clearZ < 0.5f;
    const float flip[4] = { _inverted ? 0.0f : 1.0f, 0.0f, 0.0f, 0.0f };
    _device->SetPixelShaderConstantF(0, flip, 1);

    // The picture's part of the depth (a game's depth can be larger than its picture: drawn from the top left).
    const float uMax = static_cast<float>(_screenW) / static_cast<float>(c->w);
    const float vMax = static_cast<float>(_screenH) / static_cast<float>(c->h);
    const float px = 1.0f / static_cast<float>(_snapW), py = 1.0f / static_cast<float>(_snapH); // (DX9's half pixel)
    const float v[4][6] = {
        { -1.0f - px, 1.0f + py, 0.5f, 1.0f, 0.0f, 0.0f },
        { 1.0f - px, 1.0f + py, 0.5f, 1.0f, uMax, 0.0f },
        { -1.0f - px, -1.0f + py, 0.5f, 1.0f, 0.0f, vMax },
        { 1.0f - px, -1.0f + py, 0.5f, 1.0f, uMax, vMax },
    };
    _device->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(v[0]));

    if (ownScene)
        _device->EndScene();

    // Put back as it was.
    for (UINT i = 0; i < _maxRts; ++i)
    {
        if (i > 0 || rts[0] != nullptr) // (target 0 is never set to none)
            _device->SetRenderTarget(i, rts[i]);
    }
    _device->SetDepthStencilSurface(ds);
    _device->SetViewport(&vp); // (after the targets: setting one resets the viewport)
    for (size_t i = 0; i < std::size(kStates); ++i)
        _device->SetRenderState(kStates[i], savedStates[i]);
    for (size_t i = 0; i < std::size(kSamp); ++i)
        _device->SetSamplerState(0, kSamp[i], savedSamp[i]);
    _device->SetTexture(0, tex0);
    _device->SetVertexShader(vs);
    _device->SetPixelShader(ps);
    if (decl != nullptr)
        _device->SetVertexDeclaration(decl);
    else
        _device->SetFVF(fvf);
    _device->SetStreamSource(0, vb0, vbOffset, vbStride); // (DrawPrimitiveUP leaves stream 0 empty)
    _device->SetPixelShaderConstantF(0, savedC0, 1);

    for (UINT i = 0; i < _maxRts; ++i)
        SafeRelease(rts[i]);
    SafeRelease(ds);
    SafeRelease(tex0);
    SafeRelease(vs);
    SafeRelease(ps);
    SafeRelease(decl);
    SafeRelease(vb0);

    _snapThisFrame = true;
    ++_snaps;

    LARGE_INTEGER f {};
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t1);
    _snapMs += 1000.0 * static_cast<double>(t1.QuadPart - t0.QuadPart) / static_cast<double>(f.QuadPart);
}

// NODIX_DEPTH_AB=1 (tests only): the depth read for 10 seconds, then not for 10 - its cost measured in one session,
// in one scene. (The INTZ depth and the counting stay on throughout.)
bool Dx9DepthCapture::Reading()
{
    static const bool ab = GetEnvironmentVariableA("NODIX_DEPTH_AB", nullptr, 0) > 0;
    if (!ab)
        return true;
    const bool on = (GetTickCount64() / 10000) % 2 == 0;
    static int was = -1;
    if (was != (on ? 1 : 0))
    {
        was = on ? 1 : 0;
        LOG_INFO("Dx9Depth: A/B - reading the depth {}", on ? "ON" : "OFF");
    }
    return on;
}

bool Dx9DepthCapture::FinishFrame()
{
    if (_device == nullptr)
        return false;

    std::lock_guard<std::recursive_mutex> lock(_m);
    if (_main != nullptr && Reading())
    {
        const uint32_t seg = _main->segDraws.load(std::memory_order_relaxed);
        const uint32_t segPrims = _main->segPrims.load(std::memory_order_relaxed);
        if (seg >= kMinDraws && segPrims > _bestThisFrame)
        {
            Snapshot(_main);
            _bestThisFrame = segPrims;
        }
    }

    // The scene's depth for the next frame: the one with the most primitives drawn on it in this one (with at least
    // kMinDraws draws).
    Candidate* best = nullptr;
    uint32_t bestDraws = 0;
    uint64_t bestPrims = 0;
    for (auto& [surface, c] : _cands)
    {
        c->frameDraws += c->segDraws.exchange(0, std::memory_order_relaxed);
        c->framePrims += c->segPrims.exchange(0, std::memory_order_relaxed);
        if (c->frameDraws >= kMinDraws && c->framePrims > bestPrims)
        {
            best = c.get();
            bestDraws = c->frameDraws;
            bestPrims = c->framePrims;
        }
        c->frameDraws = 0;
        c->framePrims = 0;
    }
    if (best != _main && best != nullptr)
    {
        LOG_INFO("Dx9Depth: the scene's depth is {}x{} ({}, {} draws, {} primitives in the frame)", best->w, best->h,
                 best->ours ? "made readable by us" : "the game's own INTZ", bestDraws, bestPrims);
        _main = best;
    }

    const bool fresh = _snapThisFrame;
    _snapThisFrame = false;
    _bestThisFrame = 0;

    if (++_frames % 600 == 0)
        LOG_INFO("Dx9Depth: {} frames, {} depths read ({} before a clear), {} read back; {} depth surfaces made readable, "
                 "{} of the game's own; depth {} (cleared to {:.2f}); {:.0f}% of the read depth at the cleared value",
                 _frames, _snaps, _snapsAtClear, _readbacks, _replaced, _gameOwn, _inverted ? "inverted" : "standard",
                 _clearZ, _clearShare * 100.0);
    if (_frames % 600 == 0)
    {
        // NODIX r138l: where the game drew when it was not on a readable depth
        Other* top = nullptr;
        uint64_t topPrims = 0;
        uint32_t topDraws = 0;
        for (auto& [surface, o] : _others)
        {
            const uint32_t d = o->draws.exchange(0, std::memory_order_relaxed);
            const uint64_t p = o->prims.exchange(0, std::memory_order_relaxed);
            if (p > topPrims)
            {
                top = o.get();
                topPrims = p;
                topDraws = d;
            }
        }
        const uint32_t none = _noDepthDraws.exchange(0, std::memory_order_relaxed);
        if (top != nullptr)
            LOG_INFO("Dx9Depth: drawn on a depth that is not read: {}x{} {} ({} {}), multisample {}, usage 0x{:X} - {} "
                     "draws, {} primitives in 600 frames; {} depth surfaces like it; {} draws with no depth",
                     top->w, top->h, Dx9FormatName(top->fmt), (unsigned) top->fmt,
                     (top->w >= _screenW && top->h >= _screenH) ? "covers the screen" : "smaller than the screen",
                     (unsigned) top->ms, (unsigned) top->usage, topDraws, topPrims, _others.size(), none);
        else if (none > 0)
            LOG_INFO("Dx9Depth: {} draws with no depth set in 600 frames", none);
        LOG_INFO("Dx9Depth: cost per frame on the game's thread - reading the depth {:.3f} ms, read-back wait {:.3f} ms, copy {:.3f} ms",
                 _snapMs / 600.0, _grtdMs / 600.0, _copyMs / 600.0);
        _snapMs = _grtdMs = _copyMs = 0.0;
    }
    return fresh;
}

bool Dx9DepthCapture::LockRead(Locked& out)
{
    if (_device == nullptr || _snapSurf == nullptr || _sysSurf == nullptr)
        return false;

    Internal in;
    LARGE_INTEGER f {}, t0 {}, t1 {};
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    if (FAILED(_device->GetRenderTargetData(_snapSurf, _sysSurf)))
        return false;
    QueryPerformanceCounter(&t1);
    _grtdMs += 1000.0 * static_cast<double>(t1.QuadPart - t0.QuadPart) / static_cast<double>(f.QuadPart);

    D3DLOCKED_RECT locked {};
    if (FAILED(_sysSurf->LockRect(&locked, nullptr, D3DLOCK_READONLY)) || locked.pBits == nullptr)
        return false;
    out.bits = static_cast<const BYTE*>(locked.pBits);
    out.pitch = static_cast<UINT>(locked.Pitch);
    out.w = _snapW;
    out.h = _snapH;
    return true;
}

bool Dx9DepthCapture::Readback(const std::function<void(const BYTE*, UINT, UINT, UINT)>& sink)
{
    Locked l {};
    if (!LockRead(l))
        return false;
    LARGE_INTEGER f {}, t0 {}, t1 {};
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    sink(l.bits, l.pitch, l.w, l.h);
    QueryPerformanceCounter(&t1);
    _copyMs += 1000.0 * static_cast<double>(t1.QuadPart - t0.QuadPart) / static_cast<double>(f.QuadPart);
    UnlockRead(l);
    return true;
}

void Dx9DepthCapture::UnlockRead(const Locked& l)
{
    if (l.bits == nullptr || _sysSurf == nullptr)
        return;
    const BYTE* bits = l.bits;
    const struct
    {
        INT Pitch;
    } lr { static_cast<INT>(l.pitch) };

    // (For the log: how much of it still holds the cleared value - near 100% means the depth was empty when read - and
    // the range of what it holds.)
    if (_readbacks % 120 == 0)
    {
        uint64_t seen = 0, cleared = 0;
        float lo = 1e30f, hi = -1e30f;
        const float clearOut = _inverted ? _clearZ : 1.0f - _clearZ; // (the cleared value as it was written)
        for (UINT y = 0; y < _snapH; y += 16)
        {
            const uint16_t* row = reinterpret_cast<const uint16_t*>(bits + static_cast<size_t>(y) * lr.Pitch);
            for (UINT x = 0; x < _snapW; x += 16, ++seen)
            {
                const float z = HalfToFloat(row[x]);
                cleared += std::fabs(z - clearOut) < 1e-6f ? 1u : 0u;
                lo = (std::min)(lo, z);
                hi = (std::max)(hi, z);
            }
        }
        _clearShare = seen ? static_cast<double>(cleared) / static_cast<double>(seen) : -1.0;
        LOG_DEBUG("Dx9Depth: read back {}x{}, values {:.5f}..{:.5f}, {:.0f}% at the cleared value", _snapW, _snapH, lo,
                  hi, _clearShare * 100.0);
        if (_readbacks > 0 && _readbacks % 1200 == 0)
            LOG_INFO("Dx9Depth: the read depth holds {:.5f}..{:.5f} ({:.0f}% at the cleared value)", lo, hi,
                     _clearShare * 100.0);

        // NODIX_DEPTH_DUMP=1: the depth as a picture (nodix_depth_<n>.pgm beside the game), every 1200 read-backs.
        static const bool dump = GetEnvironmentVariableA("NODIX_DEPTH_DUMP", nullptr, 0) > 0;
        if (dump && _readbacks % 1200 == 600)
        {
            float dlo = 1e30f, dhi = -1e30f;
            for (UINT y = 0; y < _snapH; ++y)
            {
                const uint16_t* row = reinterpret_cast<const uint16_t*>(bits + static_cast<size_t>(y) * lr.Pitch);
                for (UINT x = 0; x < _snapW; ++x)
                {
                    const float z = HalfToFloat(row[x]);
                    if (std::fabs(z - clearOut) > 1e-6f)
                    {
                        dlo = (std::min)(dlo, z);
                        dhi = (std::max)(dhi, z);
                    }
                }
            }
            const float span = dhi > dlo ? dhi - dlo : 1.0f;
            const std::string name = "nodix_depth_" + std::to_string(_readbacks / 1200) + ".pgm";
            if (FILE* f = fopen(name.c_str(), "wb"))
            {
                fprintf(f, "P5\n%u %u\n255\n", _snapW, _snapH);
                std::vector<unsigned char> line(_snapW);
                for (UINT y = 0; y < _snapH; ++y)
                {
                    const uint16_t* row = reinterpret_cast<const uint16_t*>(bits + static_cast<size_t>(y) * lr.Pitch);
                    for (UINT x = 0; x < _snapW; ++x)
                        line[x] = static_cast<unsigned char>(
                            std::clamp((HalfToFloat(row[x]) - dlo) / span, 0.0f, 1.0f) * 255.0f);
                    fwrite(line.data(), 1, line.size(), f);
                }
                fclose(f);
                LOG_INFO("Dx9Depth: written {} (depth as written, near 1: {:.5f}..{:.5f} as black..white)", name, dlo, dhi);
            }
        }
    }
    Internal in;
    _sysSurf->UnlockRect();
    ++_readbacks;
}
