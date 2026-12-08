#pragma once

// NODIX OptiScaler (r136): the game's depth in a DX9 game (in-process, with Dx9wDx12Bridge).
//
// DX9 cannot read a depth buffer as a texture, except in the INTZ format (D24S8 that can be sampled - NVIDIA, AMD and
// Intel all have it). So the game's screen-sized depth surfaces are made as INTZ textures in its place (the device's
// automatic one too), and the draws on each are counted. The one most drawn on is the scene's. Its depth is read into a
// half-sized R16F target (1 - z: "inverted", precise where the far depth lies): before each clear of it (when more was drawn on it than before - games clear it again for the
// weapon or the HUD) and at the Present. The bridge reads that target back and hands it to Super Motion
// (SuperMotionSetBridgeDepth): DLSS MFG / XeSS MFG then get the game's depth in place of the flat depth.

#include <d3d9.h>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>

class Dx9DepthCapture
{
  public:
    // The capture for the bridged device, or nullptr (one bridged device at a time).
    static Dx9DepthCapture* Active();
    // Set while this class calls into d3d9 itself: the hooks let those calls through untouched.
    static thread_local bool t_internal;

    ~Dx9DepthCapture();

    // On: the device, the picture's size. False when the card has no INTZ or no R16F target (nothing is changed then).
    bool Begin(IDirect3DDevice9* device, UINT screenW, UINT screenH);
    void End();
    bool IsActive() const { return _device != nullptr; }
    IDirect3DDevice9* Device() const { return _device; }

    // ---- from the hooks (the game's render thread) ----
    bool ShouldReplace(UINT w, UINT h, D3DFORMAT fmt, D3DMULTISAMPLE_TYPE ms, HANDLE* shared) const;
    HRESULT CreateReplacement(UINT w, UINT h, IDirect3DSurface9** out);
    void OnTextureCreated(IDirect3DTexture9* tex, UINT w, UINT h, DWORD usage, D3DFORMAT fmt);
    void OnSetDepth(IDirect3DSurface9* surface);
    // prims: the draw's primitive count. The scene's depth is the one with the most drawn on it (as ReShade's generic
    // depth add-on picks it, BSD-3): many small draws (a HUD, particles) weigh less than the world's geometry.
    void OnDraw(UINT prims)
    {
        if (Candidate* c = _cur.load(std::memory_order_relaxed))
        {
            c->segDraws.fetch_add(1, std::memory_order_relaxed);
            c->segPrims.fetch_add(prims, std::memory_order_relaxed);
        }
        else if (Other* o = _curOther.load(std::memory_order_relaxed))
        {
            o->draws.fetch_add(1, std::memory_order_relaxed);
            o->prims.fetch_add(prims, std::memory_order_relaxed);
        }
        else
            _noDepthDraws.fetch_add(1, std::memory_order_relaxed);
    }
    void OnClear(DWORD flags, float z);
    void ReplaceAutoDepth(const D3DPRESENT_PARAMETERS& pp);
    void OnBeforeReset();
    void OnAfterReset(const D3DPRESENT_PARAMETERS& pp, UINT screenW, UINT screenH);

    // ---- from the bridge, at the game's Present ----
    // Ends the frame: true when a fresh depth of this frame waits in the target.
    bool FinishFrame();
    // Reads the target back to the CPU: sink(bits, pitch, width, height), R16F rows.
    bool Readback(const std::function<void(const BYTE*, UINT, UINT, UINT)>& sink);
    // The same in two steps, so that the rows can be copied on another thread meanwhile: LockRead, then UnlockRead
    // (always, on the game's thread) once the copy is done.
    struct Locked
    {
        const BYTE* bits = nullptr;
        UINT pitch = 0, w = 0, h = 0;
    };
    bool LockRead(Locked& out);
    void UnlockRead(const Locked& l);
    void AddCopyMs(double ms) { _copyMs += ms; }
    // What is handed on is always near 1, far 0 (written so in the snapshot).
    bool Inverted() const { return true; }
    bool GameInverted() const { return _inverted; }

    void Forget(IDirect3DSurface9* key); // (a depth surface the game let go of)
    // How many d3d9 objects of ours are alive (each holds the device): the 32-bit bridge counts them as its own.
    UINT HeldObjects() const;

  private:
    struct Candidate
    {
        IDirect3DSurface9* surface = nullptr; // (no reference held: the game owns it)
        IDirect3DTexture9* texture = nullptr;
        UINT w = 0, h = 0;
        bool ours = false; // made by us in place of the game's depth surface
        std::atomic<uint32_t> segDraws { 0 };
        std::atomic<uint32_t> segPrims { 0 };
        uint32_t frameDraws = 0;
        uint64_t framePrims = 0;
    };

    // NODIX r138l: a depth surface the game draws on that is not readable (not replaced): said in the log with its
    // size and format, so a game whose depth never comes shows why.
    struct Other
    {
        UINT w = 0, h = 0;
        D3DFORMAT fmt = D3DFMT_UNKNOWN;
        D3DMULTISAMPLE_TYPE ms = D3DMULTISAMPLE_NONE;
        DWORD usage = 0;
        std::atomic<uint32_t> draws { 0 };
        std::atomic<uint64_t> prims { 0 };
    };
    std::unordered_map<IDirect3DSurface9*, std::unique_ptr<Other>> _others;
    std::atomic<Other*> _curOther { nullptr };
    std::atomic<uint32_t> _noDepthDraws { 0 };

    static bool Reading();
    bool EnsureTargets();
    void ReleaseTargets();
    bool EnsureShaders();
    void Snapshot(Candidate* c);
    Candidate* Register(IDirect3DSurface9* surface, IDirect3DTexture9* texture, UINT w, UINT h, bool ours);

    IDirect3DDevice9* _device = nullptr;
    UINT _screenW = 0, _screenH = 0;
    UINT _maxRts = 1;

    std::recursive_mutex _m;
    std::unordered_map<IDirect3DSurface9*, std::unique_ptr<Candidate>> _cands;
    std::atomic<Candidate*> _cur { nullptr };
    Candidate* _main = nullptr;
    IDirect3DSurface9* _autoSurface = nullptr; // ours, in place of the device's automatic depth (one reference held)

    IDirect3DTexture9* _snapTex = nullptr; // R16F, half the picture
    IDirect3DSurface9* _snapSurf = nullptr;
    IDirect3DSurface9* _sysSurf = nullptr;
    UINT _snapW = 0, _snapH = 0;
    IDirect3DVertexShader9* _vs = nullptr;
    IDirect3DPixelShader9* _ps = nullptr;
    IDirect3DVertexDeclaration9* _decl = nullptr;
    bool _shadersFailed = false;

    uint32_t _bestThisFrame = 0; // (primitives drawn on the scene's depth before the read kept so far)
    bool _snapThisFrame = false;
    float _clearZ = 1.0f;
    bool _inverted = false;

    // What the log says (every few seconds).
    uint64_t _frames = 0, _snaps = 0, _snapsAtClear = 0, _readbacks = 0;
    uint32_t _replaced = 0, _gameOwn = 0;
    double _clearShare = -1.0;
    double _snapMs = 0.0, _grtdMs = 0.0, _copyMs = 0.0; // (summed over the last 600 frames)
};
