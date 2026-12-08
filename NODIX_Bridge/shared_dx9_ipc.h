#pragma once

#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <cstdio>

static constexpr uint32_t kNodixDx9IpcMagic = 0x3958444Eu; // "NDX9"
static constexpr uint32_t kNodixDx9IpcVersion = 2u; // 2 (r137): the game's depth beside the frames
static constexpr uint32_t kNodixDx9RingSlots = 3u;

#pragma pack(push, 8)
struct alignas(8) NodixDx9Ctrl
{
    uint32_t magic;
    uint32_t version;
    uint32_t gamePid;
    uint32_t hostPid;
    uint64_t gameHwnd;
    uint32_t width;
    uint32_t height;
    uint32_t presentationInterval;
    uint32_t isEx;
    uint32_t isFullscreen;
    uint32_t sharedTexHandle32;
    uint32_t shmGeneration;
    uint32_t slotBytes;
    uint32_t rowPitch;
    volatile LONG hostReady;
    volatile LONG shutdownRequested;
    volatile LONG fallbackToShm;
    volatile LONG64 producedSeq;
    volatile LONG64 consumedSeq;
    wchar_t gameExe[260];

    // v2 (r137): the game's depth (R16_FLOAT, near 1, far 0), read by the 32-bit side (dx9_depth) and written to its own
    // ring (NodixFormatDepthName) in the slot of the frame it belongs to. depthSeq[slot] = the frame's producedSeq.
    uint32_t depthWidth;
    uint32_t depthHeight;
    uint32_t depthPitch;
    uint32_t depthSlotBytes;
    uint32_t depthGeneration; // (0: no depth ring)
    uint32_t depthInverted;
    volatile LONG64 depthSeq[kNodixDx9RingSlots];
};
#pragma pack(pop)

static_assert(offsetof(NodixDx9Ctrl, gameHwnd) == 16, "NodixDx9Ctrl gameHwnd offset mismatch");
static_assert(offsetof(NodixDx9Ctrl, hostReady) == 60, "NodixDx9Ctrl hostReady offset mismatch");
static_assert(offsetof(NodixDx9Ctrl, producedSeq) == 72, "NodixDx9Ctrl producedSeq offset mismatch");
static_assert(offsetof(NodixDx9Ctrl, consumedSeq) == 80, "NodixDx9Ctrl consumedSeq offset mismatch");
static_assert(offsetof(NodixDx9Ctrl, gameExe) == 88, "NodixDx9Ctrl gameExe offset mismatch");
static_assert(offsetof(NodixDx9Ctrl, depthWidth) == 608, "NodixDx9Ctrl depthWidth offset mismatch");
static_assert(offsetof(NodixDx9Ctrl, depthSeq) == 632, "NodixDx9Ctrl depthSeq offset mismatch");

inline void NodixFormatCtrlName(DWORD pid, wchar_t* out, size_t count)
{
    _snwprintf_s(out, count, _TRUNCATE, L"Local\\NODIX_DX9_CTRL_%lu", static_cast<unsigned long>(pid));
}

inline void NodixFormatEventName(DWORD pid, wchar_t* out, size_t count)
{
    _snwprintf_s(out, count, _TRUNCATE, L"Local\\NODIX_DX9_EVT_%lu", static_cast<unsigned long>(pid));
}

inline void NodixFormatShmName(DWORD pid, uint32_t gen, wchar_t* out, size_t count)
{
    _snwprintf_s(out, count, _TRUNCATE, L"Local\\NODIX_DX9_SHM_%lu_%lu", static_cast<unsigned long>(pid),
                 static_cast<unsigned long>(gen));
}

inline void NodixFormatDepthName(DWORD pid, uint32_t gen, wchar_t* out, size_t count)
{
    _snwprintf_s(out, count, _TRUNCATE, L"Local\\NODIX_DX9_DEPTH_%lu_%lu", static_cast<unsigned long>(pid),
                 static_cast<unsigned long>(gen));
}

// NODIX r139: one bridge per game process. A 32-bit game gets both proxies (d3d9.dll and dxgi.dll): its exe cannot tell
// which API it will use (Tomb Raider 2013 loads d3d9.dll, lists the adapters through it, then draws with DX11). The first
// bridge that takes the game's frames holds this name for as long as it runs; the other proxy then only passes through.
inline void NodixFormatOwnerName(DWORD pid, wchar_t* out, size_t count)
{
    _snwprintf_s(out, count, _TRUNCATE, L"Local\\NODIX_BRIDGE_OWNER_%lu", static_cast<unsigned long>(pid));
}

// true while a bridge of this process holds the name
inline bool NodixBridgeOwnerTaken()
{
    wchar_t name[96] = {};
    NodixFormatOwnerName(GetCurrentProcessId(), name, _countof(name));
    HANDLE h = OpenEventW(SYNCHRONIZE, FALSE, name);
    if (h == nullptr)
        return false;
    CloseHandle(h);
    return true;
}

// The name for this bridge: its handle (kept until the bridge ends), or nullptr when another bridge holds it. Should the
// name not be made at all, the bridge runs as before (INVALID_HANDLE_VALUE, nothing to close).
inline HANDLE NodixClaimBridgeOwner()
{
    wchar_t name[96] = {};
    NodixFormatOwnerName(GetCurrentProcessId(), name, _countof(name));
    HANDLE h = CreateEventW(nullptr, TRUE, FALSE, name);
    if (h == nullptr)
        return INVALID_HANDLE_VALUE;
    if (GetLastError() == ERROR_ALREADY_EXISTS)
    {
        CloseHandle(h);
        return nullptr;
    }
    return h;
}

inline void NodixReleaseBridgeOwner(HANDLE& h)
{
    if (h != nullptr && h != INVALID_HANDLE_VALUE)
        CloseHandle(h);
    h = nullptr;
}
