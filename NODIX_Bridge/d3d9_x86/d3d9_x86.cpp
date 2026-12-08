#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d9.h>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <intrin.h>
#include <algorithm>
#include <cstddef>
#include <chrono>

#include "shared_dx9_ipc.h"
#include "vtable_clean.h" // NODIX r139b: the loop breaker (d3d9's own Release / Reset, read from d3d9.dll's file)
#include "dx9_depth.h" // NODIX r137: the game's depth (OptiScaler/with_dx12, built in here too)

extern "C"
{
IDirect3D9* WINAPI Proxy_Direct3DCreate9(UINT SDKVersion);
HRESULT WINAPI Proxy_Direct3DCreate9Ex(UINT SDKVersion, IDirect3D9Ex** ppD3D);
}

namespace
{
HMODULE g_selfModule = nullptr;
CRITICAL_SECTION g_logCs;
bool g_logCsInited = false;
HANDLE g_logFile = INVALID_HANDLE_VALUE;
std::wstring g_moduleDir;
std::wstring g_gameExeName;

void InitPaths(HMODULE selfMod)
{
    wchar_t modPath[MAX_PATH] = {};
    if (GetModuleFileNameW(selfMod, modPath, MAX_PATH) > 0)
    {
        std::wstring s(modPath);
        const size_t slash = s.find_last_of(L"\\/");
        if (slash != std::wstring::npos)
            g_moduleDir = s.substr(0, slash);
    }

    wchar_t exePath[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) > 0)
    {
        std::wstring s(exePath);
        const size_t slash = s.find_last_of(L"\\/");
        g_gameExeName = (slash != std::wstring::npos) ? s.substr(slash + 1) : s;
    }
}

void LogLine(const char* fmt, ...)
{
    if (!g_logCsInited)
        return;

    EnterCriticalSection(&g_logCs);
    if (g_logFile == INVALID_HANDLE_VALUE && !g_moduleDir.empty())
    {
        const std::wstring logPath = g_moduleDir + L"\\NODIX_dx9_x86.log";
        g_logFile = CreateFileW(logPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    }

    if (g_logFile != INVALID_HANDLE_VALUE)
    {
        SYSTEMTIME st {};
        GetLocalTime(&st);

        char msg[1024] = {};
        va_list ap;
        va_start(ap, fmt);
        vsnprintf_s(msg, sizeof(msg), _TRUNCATE, fmt, ap);
        va_end(ap);

        char line[1200] = {};
        const int len = _snprintf_s(line, sizeof(line), _TRUNCATE, "[%02u:%02u:%02u.%03u] %s\r\n", st.wHour, st.wMinute,
                                    st.wSecond, st.wMilliseconds, msg);
        if (len > 0)
        {
            DWORD written = 0;
            WriteFile(g_logFile, line, static_cast<DWORD>(len), &written, nullptr);
        }
    }
    LeaveCriticalSection(&g_logCs);
}

using PFN_Direct3DCreate9 = IDirect3D9*(WINAPI*)(UINT);
using PFN_Direct3DCreate9Ex = HRESULT(WINAPI*)(UINT, IDirect3D9Ex**);
using PFN_Direct3DCreate9On12 = IDirect3D9*(WINAPI*)(UINT, void*, UINT);
using PFN_Direct3DCreate9On12Ex = HRESULT(WINAPI*)(UINT, void*, UINT, IDirect3D9Ex**);
using PFN_D3DPERF_BeginEvent = int(WINAPI*)(D3DCOLOR, LPCWSTR);
using PFN_D3DPERF_EndEvent = int(WINAPI*)(void);
using PFN_D3DPERF_GetStatus = DWORD(WINAPI*)(void);
using PFN_D3DPERF_QueryRepeatFrame = BOOL(WINAPI*)(void);
using PFN_D3DPERF_SetMarker = void(WINAPI*)(D3DCOLOR, LPCWSTR);
using PFN_D3DPERF_SetOptions = void(WINAPI*)(DWORD);
using PFN_D3DPERF_SetRegion = void(WINAPI*)(D3DCOLOR, LPCWSTR);
using PFN_DebugSetLevel = int(WINAPI*)(int);
using PFN_DebugSetMute = void(WINAPI*)(void);
using PFN_Direct3DShaderValidatorCreate9 = void*(WINAPI*)(void);
using PFN_PSGPError = void(WINAPI*)(void*, int, unsigned);
using PFN_PSGPSampleTexture = void(WINAPI*)(void*, unsigned, float (*)[4], unsigned, float (*)[4]);

struct RealD3D9
{
    HMODULE mod = nullptr;
    PFN_Direct3DCreate9 Direct3DCreate9 = nullptr;
    PFN_Direct3DCreate9Ex Direct3DCreate9Ex = nullptr;
    PFN_Direct3DCreate9On12 Direct3DCreate9On12 = nullptr;
    PFN_Direct3DCreate9On12Ex Direct3DCreate9On12Ex = nullptr;
    PFN_D3DPERF_BeginEvent D3DPERF_BeginEvent = nullptr;
    PFN_D3DPERF_EndEvent D3DPERF_EndEvent = nullptr;
    PFN_D3DPERF_GetStatus D3DPERF_GetStatus = nullptr;
    PFN_D3DPERF_QueryRepeatFrame D3DPERF_QueryRepeatFrame = nullptr;
    PFN_D3DPERF_SetMarker D3DPERF_SetMarker = nullptr;
    PFN_D3DPERF_SetOptions D3DPERF_SetOptions = nullptr;
    PFN_D3DPERF_SetRegion D3DPERF_SetRegion = nullptr;
    PFN_DebugSetLevel DebugSetLevel = nullptr;
    PFN_DebugSetMute DebugSetMute = nullptr;
    PFN_Direct3DShaderValidatorCreate9 Direct3DShaderValidatorCreate9 = nullptr;
    PFN_PSGPError PSGPError = nullptr;
    PFN_PSGPSampleTexture PSGPSampleTexture = nullptr;
} g_real;

bool EnsureRealD3D9()
{
    if (g_real.mod != nullptr)
        return true;

    wchar_t sysDir[MAX_PATH] = {};
    if (GetSystemDirectoryW(sysDir, MAX_PATH) == 0)
    {
        LogLine("ERROR: GetSystemDirectoryW failed (err=%lu)", GetLastError());
        return false;
    }

    // NODIX r139: no C runtime here (see dxgi_x86's EnsureRealDxgi: compatibility shims call into a proxy before its
    // DllMain has run)
    wchar_t sysD3d9[MAX_PATH] = {};
    lstrcpynW(sysD3d9, sysDir, MAX_PATH - 16);
    lstrcatW(sysD3d9, L"\\d3d9.dll");
    g_real.mod = LoadLibraryExW(sysD3d9, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (g_real.mod == nullptr || g_real.mod == g_selfModule)
    {
        LogLine("ERROR: Failed to load real system d3d9.dll from %ls (mod=0x%p, self=0x%p, err=%lu)",
                sysD3d9, static_cast<void*>(g_real.mod), static_cast<void*>(g_selfModule), GetLastError());
        g_real.mod = nullptr;
        return false;
    }

    auto gp = [&](const char* name) -> FARPROC { return GetProcAddress(g_real.mod, name); };
    g_real.Direct3DCreate9 = reinterpret_cast<PFN_Direct3DCreate9>(gp("Direct3DCreate9"));
    g_real.Direct3DCreate9Ex = reinterpret_cast<PFN_Direct3DCreate9Ex>(gp("Direct3DCreate9Ex"));
    if (g_real.Direct3DCreate9 == &Proxy_Direct3DCreate9)
        g_real.Direct3DCreate9 = nullptr;
    if (g_real.Direct3DCreate9Ex == &Proxy_Direct3DCreate9Ex)
        g_real.Direct3DCreate9Ex = nullptr;
    g_real.Direct3DCreate9On12 = reinterpret_cast<PFN_Direct3DCreate9On12>(gp("Direct3DCreate9On12"));
    g_real.Direct3DCreate9On12Ex = reinterpret_cast<PFN_Direct3DCreate9On12Ex>(gp("Direct3DCreate9On12Ex"));
    g_real.D3DPERF_BeginEvent = reinterpret_cast<PFN_D3DPERF_BeginEvent>(gp("D3DPERF_BeginEvent"));
    g_real.D3DPERF_EndEvent = reinterpret_cast<PFN_D3DPERF_EndEvent>(gp("D3DPERF_EndEvent"));
    g_real.D3DPERF_GetStatus = reinterpret_cast<PFN_D3DPERF_GetStatus>(gp("D3DPERF_GetStatus"));
    g_real.D3DPERF_QueryRepeatFrame = reinterpret_cast<PFN_D3DPERF_QueryRepeatFrame>(gp("D3DPERF_QueryRepeatFrame"));
    g_real.D3DPERF_SetMarker = reinterpret_cast<PFN_D3DPERF_SetMarker>(gp("D3DPERF_SetMarker"));
    g_real.D3DPERF_SetOptions = reinterpret_cast<PFN_D3DPERF_SetOptions>(gp("D3DPERF_SetOptions"));
    g_real.D3DPERF_SetRegion = reinterpret_cast<PFN_D3DPERF_SetRegion>(gp("D3DPERF_SetRegion"));
    g_real.DebugSetLevel = reinterpret_cast<PFN_DebugSetLevel>(gp("DebugSetLevel"));
    g_real.DebugSetMute = reinterpret_cast<PFN_DebugSetMute>(gp("DebugSetMute"));
    g_real.Direct3DShaderValidatorCreate9 =
        reinterpret_cast<PFN_Direct3DShaderValidatorCreate9>(gp("Direct3DShaderValidatorCreate9"));
    g_real.PSGPError = reinterpret_cast<PFN_PSGPError>(gp("PSGPError"));
    g_real.PSGPSampleTexture = reinterpret_cast<PFN_PSGPSampleTexture>(gp("PSGPSampleTexture"));

    LogLine("Loaded system d3d9.dll (%ls) at 0x%p (self=0x%p)", sysD3d9, static_cast<void*>(g_real.mod),
            static_cast<void*>(g_selfModule));
    return true;
}

using PFN_CreateDevice = HRESULT(WINAPI*)(IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS*,
                                          IDirect3DDevice9**);
using PFN_CreateDeviceEx = HRESULT(WINAPI*)(IDirect3D9Ex*, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS*,
                                            D3DDISPLAYMODEEX*, IDirect3DDevice9Ex**);
using PFN_DeviceRelease = ULONG(WINAPI*)(IDirect3DDevice9*);
using PFN_Reset = HRESULT(WINAPI*)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
using PFN_Present = HRESULT(WINAPI*)(IDirect3DDevice9*, CONST RECT*, CONST RECT*, HWND, CONST RGNDATA*);
using PFN_PresentEx = HRESULT(WINAPI*)(IDirect3DDevice9Ex*, CONST RECT*, CONST RECT*, HWND, CONST RGNDATA*, DWORD);
using PFN_ResetEx = HRESULT(WINAPI*)(IDirect3DDevice9Ex*, D3DPRESENT_PARAMETERS*, D3DDISPLAYMODEEX*);
using PFN_SwapChainPresent = HRESULT(WINAPI*)(IDirect3DSwapChain9*, CONST RECT*, CONST RECT*, HWND, CONST RGNDATA*,
                                              DWORD);

PFN_CreateDevice o_CreateDevice = nullptr;
PFN_CreateDeviceEx o_CreateDeviceEx = nullptr;
PFN_DeviceRelease o_DeviceRelease = nullptr;
PFN_Reset o_Reset = nullptr;
PFN_Present o_Present = nullptr;
PFN_PresentEx o_PresentEx = nullptr;
PFN_ResetEx o_ResetEx = nullptr;
PFN_SwapChainPresent o_SwapChainPresent = nullptr;
// d3d9's own Present code, reached without its (possibly inline-hooked) entry
PFN_Present t_Present = nullptr;
PFN_PresentEx t_PresentEx = nullptr;
PFN_SwapChainPresent t_SwapChainPresent = nullptr;
// NODIX r139b: d3d9's own Release / Reset / ResetEx as d3d9.dll's file has them in the device vtable - called once to
// end a loop between our hooks and overlays' (see vtable_clean.h)
PFN_DeviceRelease c_DeviceRelease = nullptr;
PFN_Reset c_Reset = nullptr;
PFN_ResetEx c_ResetEx = nullptr;
thread_local NodixReentry::State t_releaseEntry;
thread_local NodixReentry::State t_resetEntry;
thread_local NodixReentry::State t_resetExEntry;
// ...and d3d9's own Present code (the file's vtable entry, entered past any inline hook - MakeEntryTrampoline), for a
// Present that comes back into our hook for the same object
PFN_Present k_Present = nullptr;
PFN_PresentEx k_PresentEx = nullptr;
PFN_SwapChainPresent k_SwapChainPresent = nullptr;
thread_local NodixReentry::State t_presentEntry;
thread_local NodixReentry::State t_presentExEntry;

void LogLine(const char* fmt, ...);
void TellHookLoop(const char* name, LONG& told, bool haveClean);

// A direct way into d3d9's own code that no later inline hook can redirect: the function's first instructions, copied
// while they are still d3d9's, then a jump back behind them. Steam's overlay inline-hooks d3d9's Present and calls OUR
// hook as "the original" - calling d3d9's entry from there looped back through the overlay forever (stack overflow).
// Only prologues whose length is known are copied (hot-patchable "mov edi,edi; push ebp; mov ebp,esp", or
// "push ebp; mov ebp,esp; sub esp, imm8"); anything else keeps the plain entry.
// Reads bytes of a module's file at an RVA (headers -> section -> file offset). An already loaded module can't be
// mapped a second time (LoadLibraryEx returns the loaded, hooked copy), so the file is read as plain data.
bool ReadModuleFileBytesAtRva(const wchar_t* path, uint32_t rva, BYTE* out, size_t count)
{
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return false;

    bool ok = false;
    auto readAt = [&](DWORD offset, void* dst, DWORD size) -> bool {
        LARGE_INTEGER li {};
        li.QuadPart = offset;
        DWORD got = 0;
        return SetFilePointerEx(f, li, nullptr, FILE_BEGIN) && ReadFile(f, dst, size, &got, nullptr) && got == size;
    };

    IMAGE_DOS_HEADER dos {};
    IMAGE_NT_HEADERS32 nt {};
    if (readAt(0, &dos, sizeof(dos)) && dos.e_magic == IMAGE_DOS_SIGNATURE &&
        readAt(static_cast<DWORD>(dos.e_lfanew), &nt, sizeof(nt)) && nt.Signature == IMAGE_NT_SIGNATURE)
    {
        const DWORD secOffset = static_cast<DWORD>(dos.e_lfanew) + offsetof(IMAGE_NT_HEADERS32, OptionalHeader) +
                                nt.FileHeader.SizeOfOptionalHeader;
        for (WORD i = 0; i < nt.FileHeader.NumberOfSections && !ok; ++i)
        {
            IMAGE_SECTION_HEADER sec {};
            if (!readAt(secOffset + i * sizeof(sec), &sec, sizeof(sec)))
                break;
            const DWORD size = (std::max)(sec.Misc.VirtualSize, sec.SizeOfRawData);
            if (rva >= sec.VirtualAddress && rva + count <= sec.VirtualAddress + size)
                ok = readAt(sec.PointerToRawData + (rva - sec.VirtualAddress), out, static_cast<DWORD>(count));
        }
    }
    CloseHandle(f);
    return ok;
}

void* MakeEntryTrampoline(void* fn, const char* name)
{
    if (fn == nullptr)
        return nullptr;

    const BYTE* code = static_cast<const BYTE*>(fn);

    // Already inline-hooked (a jump where d3d9's first instructions were - Steam's overlay hooks before the game makes
    // its device): the untouched bytes are in d3d9.dll's file, mapped as an image so they sit at the same RVA.
    BYTE clean[8] = {};
    std::memcpy(clean, code, sizeof(clean));
    if (code[0] == 0xE9)
    {
        HMODULE mod = nullptr;
        wchar_t modPath[MAX_PATH] = {};
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(fn), &mod) &&
            GetModuleFileNameW(mod, modPath, MAX_PATH) > 0)
        {
            const uint32_t rva =
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(fn) - reinterpret_cast<uintptr_t>(mod));
            BYTE disk[8] = {};
            if (ReadModuleFileBytesAtRva(modPath, rva, disk, sizeof(disk)))
            {
                // the hook only replaced the first 5 bytes; what follows must still match
                if (std::memcmp(disk + 5, code + 5, 3) == 0)
                    std::memcpy(clean, disk, sizeof(clean));
                LogLine("%s is hooked; d3d9.dll file bytes: %02X %02X %02X %02X %02X %02X %02X %02X", name, disk[0],
                        disk[1], disk[2], disk[3], disk[4], disk[5], disk[6], disk[7]);
            }
        }
    }

    size_t len = 0;
    if (clean[0] == 0x8B && clean[1] == 0xFF && clean[2] == 0x55 && clean[3] == 0x8B && clean[4] == 0xEC)
        len = 5;
    else if (code[0] != 0xE9 && code[0] == 0x55 && code[1] == 0x8B && code[2] == 0xEC && code[3] == 0x83 &&
             code[4] == 0xEC)
        len = 6;

    LogLine("%s entry bytes: %02X %02X %02X %02X %02X %02X %02X %02X -> %s", name, code[0], code[1], code[2],
            code[3], code[4], code[5], code[6], code[7], len != 0 ? "trampoline" : "no trampoline (unknown prologue)");
    if (len == 0)
        return nullptr;

    BYTE* t = static_cast<BYTE*>(VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (t == nullptr)
        return nullptr;
    std::memcpy(t, clean, len);
    t[len] = 0xE9;
    const intptr_t rel = reinterpret_cast<intptr_t>(code + len) - reinterpret_cast<intptr_t>(t + len + 5);
    std::memcpy(t + len + 1, &rel, 4);
    FlushInstructionCache(GetCurrentProcess(), t, 32);
    return t;
}

bool PatchVtableSlot(void* obj, size_t index, void* hookFn, void** outOrig)
{
    if (obj == nullptr || hookFn == nullptr)
        return false;

    void** vtable = *reinterpret_cast<void***>(obj);
    if (vtable == nullptr)
        return false;

    if (vtable[index] == hookFn)
        return true;

    // NODIX r139: each vtable slot is patched once - patched again after an overlay hooked it behind us, our "original"
    // and the overlay's would call each other for ever (see dxgi_x86's PatchVtableSlot; Tomb Raider 2013, Steam + Epic
    // overlays). Nothing here ever puts a slot back, so a slot seen before still leads to our hook.
    static void** patched[64] = {};
    static int patchedCount = 0;
    for (int i = 0; i < patchedCount; ++i)
        if (patched[i] == &vtable[index])
            return true;
    if (patchedCount < 64)
        patched[patchedCount++] = &vtable[index];

    DWORD oldProt = 0;
    if (!VirtualProtect(&vtable[index], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt))
        return false;

    if (outOrig != nullptr && *outOrig == nullptr)
        *outOrig = vtable[index];

    vtable[index] = hookFn;
    VirtualProtect(&vtable[index], sizeof(void*), oldProt, &oldProt);
    return true;
}

// Steam's overlay (gameoverlayrenderer.dll) hooks d3d9's Present code and calls Present again through the vtable.
// With our hook in the vtable that call came back to us and we called the overlay again: endless recursion, stack
// overflow (0xC00000FD) on the first frame. While the original runs, the vtable holds the original - the game then runs
// exactly as without the bridge - and our hook is put back afterwards.
void WriteVtableSlot(void** slot, void* fn)
{
    DWORD oldProt = 0;
    if (VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt))
    {
        *slot = fn;
        VirtualProtect(slot, sizeof(void*), oldProt, &oldProt);
    }
}

struct ScopedVtableOriginal
{
    void** slot = nullptr;
    void* hook = nullptr;
    ScopedVtableOriginal(void* obj, size_t index, void* original, void* hookFn)
    {
        if (obj == nullptr || original == nullptr)
            return;
        void** vtable = *reinterpret_cast<void***>(obj);
        if (vtable == nullptr || vtable[index] != hookFn)
            return;
        slot = &vtable[index];
        hook = hookFn;
        WriteVtableSlot(slot, original);
    }
    ~ScopedVtableOriginal()
    {
        if (slot != nullptr)
            WriteVtableSlot(slot, hook);
    }
    ScopedVtableOriginal(const ScopedVtableOriginal&) = delete;
    ScopedVtableOriginal& operator=(const ScopedVtableOriginal&) = delete;
};

// NODIX r139b: d3d9's own code for a vtable slot - the entry d3d9.dll's file has, past an inline hook when one is there
// Windows 10/11's d3d9 builds each device's vtable at run time in its own heap memory (not in d3d9.dll's image), so
// the file has nothing to read for a device: there the entry is taken from the vtable itself while it still leads into
// d3d9.dll (before our patch; an overlay's patch there is not taken).
bool InD3D9Image(const void* p, uintptr_t base, uintptr_t size)
{
    const uintptr_t a = reinterpret_cast<uintptr_t>(p);
    return a >= base && a < base + size;
}

// The heap vtable is put together from tables in d3d9.dll's read-only data (Windows 11: the best of them shares about
// 99 of 119 slots - d3d9 takes some methods from others by device type). An overlay that hooked the device inside
// CreateDevice (before we see it - Steam's does) changed some slots of it. d3d9's tables for devices start alike (the
// same QueryInterface and AddRef); the slot is taken only when every one of them that fits the device holds the same
// function there (Release, Reset and Present are shared by all of them), and it is d3d9's code.
void* D3D9TemplateEntry(void* const* vt, size_t index, size_t slotCount)
{
    if (vt == nullptr || g_real.mod == nullptr || index >= slotCount)
        return nullptr;
    const uintptr_t base = reinterpret_cast<uintptr_t>(g_real.mod);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const uintptr_t size = nt->OptionalHeader.SizeOfImage;
    if (!InD3D9Image(vt[0], base, size) || !InD3D9Image(vt[1], base, size))
        return nullptr;

    size_t own = 0; // the slots still d3d9's own
    for (size_t i = 0; i < slotCount; ++i)
        if (InD3D9Image(vt[i], base, size))
            ++own;

    void* found = nullptr;
    size_t candidates = 0;
    size_t bestMatched = 0;
    bool disagree = false;
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD s = 0; s < nt->FileHeader.NumberOfSections; ++s, ++sec)
    {
        // (any readable section: Windows' own DLLs keep read-only data in .text too)
        if ((sec->Characteristics & IMAGE_SCN_MEM_READ) == 0 || (sec->Characteristics & IMAGE_SCN_MEM_WRITE) != 0 ||
            sec->Misc.VirtualSize < slotCount * sizeof(void*))
            continue;
        void* const* p = reinterpret_cast<void* const*>(base + sec->VirtualAddress);
        const size_t n = sec->Misc.VirtualSize / sizeof(void*) - slotCount;
        for (size_t k = 0; k <= n; ++k)
        {
            void* const* t = p + k;
            if (t[0] != vt[0] || t[1] != vt[1])
                continue;
            size_t matched = 0;
            for (size_t i = 0; i < slotCount; ++i)
                if (t[i] == vt[i])
                    ++matched;
            if (matched * 4 < own) // (not one of the device's tables)
                continue;
            ++candidates;
            if (matched > bestMatched)
                bestMatched = matched;
            if (!InD3D9Image(t[index], base, size) || (found != nullptr && found != t[index]))
                disagree = true;
            else
                found = t[index];
        }
    }
    if (found == nullptr || disagree || bestMatched * 2 < own)
    {
        LogLine("d3d9's own function for slot %u not found (%u of %u slots still d3d9's, %u tables fit, best %u same%s)",
                static_cast<unsigned>(index), static_cast<unsigned>(own), static_cast<unsigned>(slotCount),
                static_cast<unsigned>(candidates), static_cast<unsigned>(bestMatched),
                disagree ? ", they differ there" : "");
        return nullptr;
    }
    return found;
}

// slotCount: the device's methods (119, or 134 for IDirect3DDevice9Ex) - 0 for an object whose vtable is in the image
void* D3D9OwnEntry(void* obj, size_t index, size_t slotCount = 0)
{
    void* fn = NodixCleanVtableEntry(obj, index, L"d3d9.dll", g_selfModule);
    if (fn != nullptr || obj == nullptr || g_real.mod == nullptr)
        return fn;
    void* const* vt = *reinterpret_cast<void* const* const*>(obj);
    void* cur = vt[index];
    HMODULE m = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(cur), &m) &&
        m == g_real.mod)
        return cur;
    return slotCount != 0 ? D3D9TemplateEntry(vt, index, slotCount) : nullptr;
}

void* CleanD3D9Entry(void* obj, size_t index, const char* name, size_t slotCount = 0)
{
    void* fn = D3D9OwnEntry(obj, index, slotCount);
    if (fn == nullptr)
        return nullptr;
    void* t = MakeEntryTrampoline(fn, name);
    return t != nullptr ? t : fn;
}

template <typename T> void SafeRelease(T*& ptr)
{
    if (ptr != nullptr)
    {
        ptr->Release();
        ptr = nullptr;
    }
}

void FormatAddressModule(void* addr, wchar_t* outBuf, size_t outCount)
{
    if (outBuf == nullptr || outCount == 0)
        return;

    if (addr == nullptr)
    {
        wcsncpy_s(outBuf, outCount, L"<null>", _TRUNCATE);
        return;
    }

    HMODULE mod = nullptr;
    wchar_t modPath[MAX_PATH] = {};
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(addr), &mod) &&
        mod != nullptr && GetModuleFileNameW(mod, modPath, MAX_PATH) > 0)
    {
        const unsigned long rva =
            static_cast<unsigned long>(reinterpret_cast<uintptr_t>(addr) - reinterpret_cast<uintptr_t>(mod));
        const wchar_t* modName = wcsrchr(modPath, L'\\');
        modName = (modName != nullptr) ? (modName + 1) : modPath;
        _snwprintf_s(outBuf, outCount, _TRUNCATE, L"%ls+0x%08lX", modName, rva);
        return;
    }

    wcsncpy_s(outBuf, outCount, L"<unknown>", _TRUNCATE);
}

void ApplyBorderlessFullscreen(HWND hwnd)
{
    if (hwnd == nullptr || !IsWindow(hwnd))
        return;

    const DWORD wndTid = GetWindowThreadProcessId(hwnd, nullptr);
    const DWORD curTid = GetCurrentThreadId();
    if (wndTid != 0 && wndTid != curTid)
    {
        LogLine("Skipping ApplyBorderlessFullscreen: cross-thread (wndTid=%lu, curTid=%lu)", wndTid, curTid);
        return;
    }

    HMONITOR hMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi {};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hMon, &mi))
        return;

    RECT wr {};
    const bool gotRect = (GetWindowRect(hwnd, &wr) != FALSE);
    const LONG_PTR curStyle = GetWindowLongPtrW(hwnd, GWL_STYLE);
    if (gotRect && (curStyle & WS_CAPTION) == 0 && wr.left <= mi.rcMonitor.left && wr.top <= mi.rcMonitor.top &&
        wr.right >= mi.rcMonitor.right && wr.bottom >= mi.rcMonitor.bottom)
    {
        static bool loggedAlreadyCovers = false;
        if (!loggedAlreadyCovers)
        {
            loggedAlreadyCovers = true;
            LogLine("gameHwnd already covers monitor; skipping borderless resize");
        }
        return;
    }

    const int w = mi.rcMonitor.right - mi.rcMonitor.left;
    const int h = mi.rcMonitor.bottom - mi.rcMonitor.top;
    const long curW = gotRect ? (wr.right - wr.left) : 0L;
    const long curH = gotRect ? (wr.bottom - wr.top) : 0L;
    LogLine("Applying borderless fullscreen to 0x%p (%ldx%ld -> %dx%d)", static_cast<void*>(hwnd), curW, curH, w, h);

    LONG_PTR style = curStyle;
    style &= ~(WS_CAPTION | WS_THICKFRAME | WS_BORDER | WS_DLGFRAME | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX);
    style |= (WS_POPUP | WS_VISIBLE);
    SetWindowLongPtrW(hwnd, GWL_STYLE, style);

    LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    exStyle &= ~(WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_DLGMODALFRAME);
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE, exStyle);

    SetWindowPos(hwnd, nullptr, mi.rcMonitor.left, mi.rcMonitor.top, w, h,
                 SWP_FRAMECHANGED | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    LogLine("ApplyBorderlessFullscreen done");
}

void ResolveWindowSize(HWND hwnd, UINT& width, UINT& height)
{
    if ((width != 0 && height != 0) || hwnd == nullptr)
        return;

    RECT rc {};
    if (GetClientRect(hwnd, &rc))
    {
        if (width == 0 && rc.right > rc.left)
            width = static_cast<UINT>(rc.right - rc.left);
        if (height == 0 && rc.bottom > rc.top)
            height = static_cast<UINT>(rc.bottom - rc.top);
    }
}

void PrepareWindowedPP(D3DPRESENT_PARAMETERS& pp, HWND gameHwnd, UINT width, UINT height)
{
    pp.hDeviceWindow = gameHwnd;
    pp.Windowed = TRUE;
    pp.FullScreen_RefreshRateInHz = 0;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    pp.BackBufferWidth = width;
    pp.BackBufferHeight = height;

    if (pp.BackBufferCount == 0)
        pp.BackBufferCount = 1;
    if (pp.BackBufferFormat != D3DFMT_A8R8G8B8 && pp.BackBufferFormat != D3DFMT_X8R8G8B8)
        pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    if (pp.SwapEffect == D3DSWAPEFFECT_FLIP || pp.SwapEffect == D3DSWAPEFFECT_FLIPEX)
        pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
}

struct BridgeState
{
    IDirect3DDevice9* device = nullptr;
    IDirect3DSwapChain9* primarySwapChain = nullptr;
    HWND gameHwnd = nullptr;
    UINT width = 0;
    UINT height = 0;
    UINT presentationInterval = 0;
    bool isEx = false;
    bool isFullscreen = false;
    bool pendingBorderless = false;
    bool forceStretchToStaging = false;
    bool loggedFirstPresent = false;
    bool loggedFirstPresentResult = false;
    bool loggedFirstPush = false;
    uint32_t pushFailLogs = 0;
    uint32_t presentFailLogs = 0;
    LONG bridgeOwnedRefs = 0;
    bool inReset = false; // NODIX r139b: our objects are let go of for a Reset - the count says nothing then

    D3DFORMAT transferFormat = D3DFMT_A8R8G8B8;
    bool useSharedTex = false;
    IDirect3DTexture9* sharedTex = nullptr;
    IDirect3DSurface9* sharedSurf = nullptr;
    HANDLE sharedHandle = nullptr;
    IDirect3DQuery9* eventQuery = nullptr;

    IDirect3DSurface9* stagingRtSurf = nullptr;
    IDirect3DSurface9* sysMemSurf = nullptr;

    HANDLE hCtrlMap = nullptr;
    NodixDx9Ctrl* ctrl = nullptr;
    HANDLE hEvt = nullptr;
    HANDLE hShmMap = nullptr;
    BYTE* shmBase = nullptr;
    uint32_t shmGen = 0;
    HANDLE hHostProcess = nullptr;
    bool hostLaunched = false;

    // NODIX r137: the game's depth (dx9_depth), and the ring it goes to the host in (NodixFormatDepthName).
    Dx9DepthCapture depth;
    HANDLE hDepthMap = nullptr;
    BYTE* depthBase = nullptr;
    uint32_t depthGen = 0;
    UINT depthW = 0;
    UINT depthH = 0;
    UINT depthPitch = 0;
    UINT depthSlotBytes = 0;
    uint32_t depthSent = 0;
};

CRITICAL_SECTION g_bridgeCs;
bool g_bridgeCsInited = false;
BridgeState* g_bridge = nullptr;
HANDLE g_ownerClaim = nullptr; // NODIX r139: this process's one bridge (shared_dx9_ipc.h)
thread_local bool g_inCreateDevice = false;
thread_local bool g_inDevicePresent = false;
thread_local int g_swapChainPresentDepth = 0;

LONG ProbeDeviceRefCount(IDirect3DDevice9* dev)
{
    if (dev == nullptr)
        return 0;
    dev->AddRef();
    if (o_DeviceRelease != nullptr)
        return static_cast<LONG>(o_DeviceRelease(dev));
    return static_cast<LONG>(dev->Release());
}

void ReleaseD3D9BridgeSurfaces(BridgeState* b)
{
    if (b == nullptr)
        return;

    SafeRelease(b->eventQuery);
    SafeRelease(b->sharedSurf);
    SafeRelease(b->sharedTex);
    b->sharedHandle = nullptr;
    SafeRelease(b->sysMemSurf);
    SafeRelease(b->stagingRtSurf);
    b->useSharedTex = false;
    b->bridgeOwnedRefs = 0;
}

void CloseShmRing(BridgeState* b)
{
    if (b == nullptr)
        return;
    if (b->shmBase != nullptr)
    {
        UnmapViewOfFile(b->shmBase);
        b->shmBase = nullptr;
    }
    if (b->hShmMap != nullptr)
    {
        CloseHandle(b->hShmMap);
        b->hShmMap = nullptr;
    }
}

bool CreateShmRing(BridgeState* b, uint32_t width, uint32_t height)
{
    if (b == nullptr || width == 0 || height == 0)
        return false;

    CloseShmRing(b);

    const uint64_t rowPitch = static_cast<uint64_t>(width) * 4ull;
    const uint64_t slotBytes = rowPitch * static_cast<uint64_t>(height);
    const uint64_t totalBytes = slotBytes * kNodixDx9RingSlots;
    if (totalBytes == 0 || totalBytes > 0x40000000ull)
        return false;

    const uint32_t nextGen = b->shmGen + 1u;
    wchar_t shmName[128] = {};
    NodixFormatShmName(GetCurrentProcessId(), nextGen, shmName, _countof(shmName));

    HANDLE hMap = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                     static_cast<DWORD>(totalBytes >> 32), static_cast<DWORD>(totalBytes & 0xFFFFFFFFu),
                                     shmName);
    if (hMap == nullptr)
    {
        LogLine("ERROR: CreateFileMappingW(%ls, %llu bytes) failed (err=%lu)", shmName, totalBytes, GetLastError());
        return false;
    }

    BYTE* view = static_cast<BYTE*>(MapViewOfFile(hMap, FILE_MAP_WRITE, 0, 0, static_cast<SIZE_T>(totalBytes)));
    if (view == nullptr)
    {
        LogLine("ERROR: MapViewOfFile(%ls) failed (err=%lu)", shmName, GetLastError());
        CloseHandle(hMap);
        return false;
    }

    b->hShmMap = hMap;
    b->shmBase = view;
    b->shmGen = nextGen;

    if (b->ctrl != nullptr)
    {
        b->ctrl->rowPitch = static_cast<uint32_t>(rowPitch);
        b->ctrl->slotBytes = static_cast<uint32_t>(slotBytes);
        b->ctrl->width = width;
        b->ctrl->height = height;
        b->ctrl->sharedTexHandle32 = 0;
        MemoryBarrier();
        b->ctrl->shmGeneration = nextGen;
    }

    LogLine("Created SHM ring gen=%lu (%ux%u, %llu bytes total)", nextGen, width, height, totalBytes);
    return true;
}

bool InitD3D9BridgeSurfaces(BridgeState* b)
{
    if (b == nullptr || b->device == nullptr || b->width == 0 || b->height == 0)
        return false;

    ReleaseD3D9BridgeSurfaces(b);

    const LONG refsBefore = ProbeDeviceRefCount(b->device);

    b->transferFormat = D3DFMT_A8R8G8B8;
    IDirect3DSurface9* bb0 = nullptr;
    if (SUCCEEDED(b->device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb0)) && bb0 != nullptr)
    {
        D3DSURFACE_DESC desc {};
        if (SUCCEEDED(bb0->GetDesc(&desc)) && (desc.Format == D3DFMT_A8R8G8B8 || desc.Format == D3DFMT_X8R8G8B8))
            b->transferFormat = desc.Format;
        bb0->Release();
    }

    if (b->isEx && InterlockedCompareExchange(&b->ctrl->fallbackToShm, 0, 0) == 0)
    {
        HANDLE hShared = nullptr;
        IDirect3DTexture9* tex = nullptr;
        if (SUCCEEDED(b->device->CreateTexture(b->width, b->height, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8,
                                               D3DPOOL_DEFAULT, &tex, &hShared)) &&
            tex != nullptr && hShared != nullptr)
        {
            IDirect3DSurface9* surf = nullptr;
            if (SUCCEEDED(tex->GetSurfaceLevel(0, &surf)) && surf != nullptr)
            {
                b->sharedTex = tex;
                b->sharedSurf = surf;
                b->sharedHandle = hShared;
                b->useSharedTex = true;
                b->device->CreateQuery(D3DQUERYTYPE_EVENT, &b->eventQuery);
                if (b->ctrl != nullptr)
                {
                    b->ctrl->width = b->width;
                    b->ctrl->height = b->height;
                    b->ctrl->rowPitch = b->width * 4u;
                    b->ctrl->slotBytes = b->width * b->height * 4u;
                    b->ctrl->sharedTexHandle32 = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(hShared));
                    MemoryBarrier();
                    b->ctrl->shmGeneration = ++b->shmGen;
                }
                const LONG refsAfter = ProbeDeviceRefCount(b->device);
                b->bridgeOwnedRefs = (refsAfter > refsBefore) ? (refsAfter - refsBefore) : 0;
                LogLine("Initialized D3D9Ex shared GPU texture (%ux%u, handle=0x%08lX, ownedRefs=%ld)", b->width,
                        b->height, static_cast<unsigned long>(reinterpret_cast<uintptr_t>(hShared)),
                        b->bridgeOwnedRefs);
                return true;
            }
            SafeRelease(tex);
        }
    }

    HRESULT hr = b->device->CreateRenderTarget(b->width, b->height, b->transferFormat, D3DMULTISAMPLE_NONE, 0, FALSE,
                                               &b->stagingRtSurf, nullptr);
    if (FAILED(hr) || b->stagingRtSurf == nullptr)
    {
        b->transferFormat = D3DFMT_A8R8G8B8;
        hr = b->device->CreateRenderTarget(b->width, b->height, b->transferFormat, D3DMULTISAMPLE_NONE, 0, FALSE,
                                           &b->stagingRtSurf, nullptr);
        if (FAILED(hr) || b->stagingRtSurf == nullptr)
        {
            LogLine("ERROR: CreateRenderTarget failed (hr=0x%08lX)", hr);
            return false;
        }
    }

    hr = b->device->CreateOffscreenPlainSurface(b->width, b->height, b->transferFormat, D3DPOOL_SYSTEMMEM,
                                                &b->sysMemSurf, nullptr);
    if (FAILED(hr) || b->sysMemSurf == nullptr)
    {
        LogLine("ERROR: CreateOffscreenPlainSurface failed (hr=0x%08lX)", hr);
        SafeRelease(b->stagingRtSurf);
        return false;
    }

    if (!CreateShmRing(b, b->width, b->height))
    {
        ReleaseD3D9BridgeSurfaces(b);
        return false;
    }

    const LONG refsAfter = ProbeDeviceRefCount(b->device);
    b->bridgeOwnedRefs = (refsAfter > refsBefore) ? (refsAfter - refsBefore) : 0;
    LogLine("Initialized D3D9 GetRenderTargetData+SHM path (%ux%u, fmt=%u, ownedRefs=%ld)", b->width, b->height,
            static_cast<unsigned>(b->transferFormat), b->bridgeOwnedRefs);
    return true;
}

bool LaunchHost64(BridgeState* b)
{
    if (b == nullptr || b->hostLaunched || g_moduleDir.empty())
        return false;

    std::wstring hostExe = g_moduleDir + L"\\NODIX\\NODIX_Host64.exe";
    if (GetFileAttributesW(hostExe.c_str()) == INVALID_FILE_ATTRIBUTES)
    {
        const std::wstring altExe = g_moduleDir + L"\\NODIX_Host64.exe";
        if (GetFileAttributesW(altExe.c_str()) != INVALID_FILE_ATTRIBUTES)
            hostExe = altExe;
    }

    if (GetFileAttributesW(hostExe.c_str()) == INVALID_FILE_ATTRIBUTES)
    {
        LogLine("ERROR: NODIX_Host64.exe not found next to d3d9.dll (%ls)", hostExe.c_str());
        return false;
    }

    wchar_t cmdLine[512] = {};
    _snwprintf_s(cmdLine, _countof(cmdLine), _TRUNCATE, L"\"%ls\" --pid %lu", hostExe.c_str(),
                 static_cast<unsigned long>(GetCurrentProcessId()));

    STARTUPINFOW si {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi {};
    if (!CreateProcessW(hostExe.c_str(), cmdLine, nullptr, nullptr, FALSE, 0, nullptr, g_moduleDir.c_str(), &si, &pi))
    {
        LogLine("ERROR: CreateProcessW(%ls) failed (err=%lu)", hostExe.c_str(), GetLastError());
        return false;
    }

    CloseHandle(pi.hThread);
    b->hHostProcess = pi.hProcess;
    b->hostLaunched = true;
    LogLine("Launched NODIX_Host64.exe (hostPid=%lu, cwd=%ls)", static_cast<unsigned long>(pi.dwProcessId),
            g_moduleDir.c_str());
    return true;
}

// ---- NODIX r137: the game's depth (OptiScaler/with_dx12/dx9_depth.h, the same code as in 64-bit DX9 games). The
// hooks let each call through; the capture only watches, except CreateDepthStencilSurface, where a screen-sized depth is
// made as a readable INTZ texture in its place. What it reads goes to the host beside each frame.
using PFN_CreateTexture = HRESULT(WINAPI*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL,
                                           IDirect3DTexture9**, HANDLE*);
using PFN_CreateDepthStencilSurface = HRESULT(WINAPI*)(IDirect3DDevice9*, UINT, UINT, D3DFORMAT, D3DMULTISAMPLE_TYPE,
                                                       DWORD, BOOL, IDirect3DSurface9**, HANDLE*);
using PFN_SetDepthStencilSurface = HRESULT(WINAPI*)(IDirect3DDevice9*, IDirect3DSurface9*);
using PFN_Clear = HRESULT(WINAPI*)(IDirect3DDevice9*, DWORD, CONST D3DRECT*, DWORD, D3DCOLOR, float, DWORD);
using PFN_DrawPrimitive = HRESULT(WINAPI*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT);
using PFN_DrawIndexedPrimitive = HRESULT(WINAPI*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT);
using PFN_DrawPrimitiveUP = HRESULT(WINAPI*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, CONST void*, UINT);
using PFN_DrawIndexedPrimitiveUP = HRESULT(WINAPI*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT, UINT, CONST void*,
                                                    D3DFORMAT, CONST void*, UINT);

PFN_CreateTexture o_CreateTexture = nullptr;
PFN_CreateDepthStencilSurface o_CreateDepthStencilSurface = nullptr;
PFN_SetDepthStencilSurface o_SetDepthStencilSurface = nullptr;
PFN_Clear o_Clear = nullptr;
PFN_DrawPrimitive o_DrawPrimitive = nullptr;
PFN_DrawIndexedPrimitive o_DrawIndexedPrimitive = nullptr;
PFN_DrawPrimitiveUP o_DrawPrimitiveUP = nullptr;
PFN_DrawIndexedPrimitiveUP o_DrawIndexedPrimitiveUP = nullptr;
bool g_depthHooksInstalled = false;
uint32_t g_depthGenCounter = 0; // (names never reused in this process)

Dx9DepthCapture* DepthFor(IDirect3DDevice9* device)
{
    if (Dx9DepthCapture::t_internal)
        return nullptr;
    Dx9DepthCapture* d = Dx9DepthCapture::Active();
    return d != nullptr && d->Device() == device ? d : nullptr;
}

HRESULT WINAPI hkCreateTexture(IDirect3DDevice9* This, UINT Width, UINT Height, UINT Levels, DWORD Usage,
                               D3DFORMAT Format, D3DPOOL Pool, IDirect3DTexture9** ppTexture, HANDLE* pSharedHandle)
{
    const HRESULT hr = o_CreateTexture(This, Width, Height, Levels, Usage, Format, Pool, ppTexture, pSharedHandle);
    if (SUCCEEDED(hr) && (Usage & D3DUSAGE_DEPTHSTENCIL) != 0 && ppTexture != nullptr && *ppTexture != nullptr)
        if (auto* d = DepthFor(This))
            d->OnTextureCreated(*ppTexture, Width, Height, Usage, Format);
    return hr;
}

HRESULT WINAPI hkCreateDepthStencilSurface(IDirect3DDevice9* This, UINT Width, UINT Height, D3DFORMAT Format,
                                           D3DMULTISAMPLE_TYPE MultiSample, DWORD MultisampleQuality, BOOL Discard,
                                           IDirect3DSurface9** ppSurface, HANDLE* pSharedHandle)
{
    if (ppSurface != nullptr)
        if (auto* d = DepthFor(This); d != nullptr && d->ShouldReplace(Width, Height, Format, MultiSample, pSharedHandle))
            if (SUCCEEDED(d->CreateReplacement(Width, Height, ppSurface)))
                return D3D_OK;
    return o_CreateDepthStencilSurface(This, Width, Height, Format, MultiSample, MultisampleQuality, Discard, ppSurface,
                                       pSharedHandle);
}

HRESULT WINAPI hkSetDepthStencilSurface(IDirect3DDevice9* This, IDirect3DSurface9* pNewZStencil)
{
    const HRESULT hr = o_SetDepthStencilSurface(This, pNewZStencil);
    if (SUCCEEDED(hr))
        if (auto* d = DepthFor(This))
            d->OnSetDepth(pNewZStencil);
    return hr;
}

HRESULT WINAPI hkClear(IDirect3DDevice9* This, DWORD Count, CONST D3DRECT* pRects, DWORD Flags, D3DCOLOR Color, float Z,
                       DWORD Stencil)
{
    if ((Flags & D3DCLEAR_ZBUFFER) != 0)
        if (auto* d = DepthFor(This))
            d->OnClear(Flags, Z);
    return o_Clear(This, Count, pRects, Flags, Color, Z, Stencil);
}

HRESULT WINAPI hkDrawPrimitive(IDirect3DDevice9* This, D3DPRIMITIVETYPE PrimitiveType, UINT StartVertex,
                               UINT PrimitiveCount)
{
    if (auto* d = DepthFor(This))
        d->OnDraw(PrimitiveCount);
    return o_DrawPrimitive(This, PrimitiveType, StartVertex, PrimitiveCount);
}

HRESULT WINAPI hkDrawIndexedPrimitive(IDirect3DDevice9* This, D3DPRIMITIVETYPE PrimitiveType, INT BaseVertexIndex,
                                      UINT MinVertexIndex, UINT NumVertices, UINT startIndex, UINT primCount)
{
    if (auto* d = DepthFor(This))
        d->OnDraw(primCount);
    return o_DrawIndexedPrimitive(This, PrimitiveType, BaseVertexIndex, MinVertexIndex, NumVertices, startIndex,
                                  primCount);
}

HRESULT WINAPI hkDrawPrimitiveUP(IDirect3DDevice9* This, D3DPRIMITIVETYPE PrimitiveType, UINT PrimitiveCount,
                                 CONST void* pVertexStreamZeroData, UINT VertexStreamZeroStride)
{
    if (auto* d = DepthFor(This))
        d->OnDraw(PrimitiveCount);
    return o_DrawPrimitiveUP(This, PrimitiveType, PrimitiveCount, pVertexStreamZeroData, VertexStreamZeroStride);
}

HRESULT WINAPI hkDrawIndexedPrimitiveUP(IDirect3DDevice9* This, D3DPRIMITIVETYPE PrimitiveType, UINT MinVertexIndex,
                                        UINT NumVertices, UINT PrimitiveCount, CONST void* pIndexData,
                                        D3DFORMAT IndexDataFormat, CONST void* pVertexStreamZeroData,
                                        UINT VertexStreamZeroStride)
{
    if (auto* d = DepthFor(This))
        d->OnDraw(PrimitiveCount);
    return o_DrawIndexedPrimitiveUP(This, PrimitiveType, MinVertexIndex, NumVertices, PrimitiveCount, pIndexData,
                                    IndexDataFormat, pVertexStreamZeroData, VertexStreamZeroStride);
}

// [SuperMotion] Dx9Depth in OptiScaler.ini beside the game (on unless it says false, as OptiScaler's own default).
bool DepthWanted()
{
    wchar_t value[16] = {};
    const std::wstring ini = g_moduleDir + L"\\OptiScaler.ini";
    GetPrivateProfileStringW(L"SuperMotion", L"Dx9Depth", L"auto", value, _countof(value), ini.c_str());
    return _wcsicmp(value, L"false") != 0 && wcscmp(value, L"0") != 0;
}

void InstallDepthHooks(IDirect3DDevice9* dev)
{
    if (g_depthHooksInstalled || dev == nullptr)
        return;
    bool ok = PatchVtableSlot(dev, 23, reinterpret_cast<void*>(&hkCreateTexture), reinterpret_cast<void**>(&o_CreateTexture));
    ok = ok && PatchVtableSlot(dev, 29, reinterpret_cast<void*>(&hkCreateDepthStencilSurface),
                               reinterpret_cast<void**>(&o_CreateDepthStencilSurface));
    ok = ok && PatchVtableSlot(dev, 39, reinterpret_cast<void*>(&hkSetDepthStencilSurface),
                               reinterpret_cast<void**>(&o_SetDepthStencilSurface));
    ok = ok && PatchVtableSlot(dev, 43, reinterpret_cast<void*>(&hkClear), reinterpret_cast<void**>(&o_Clear));
    ok = ok && PatchVtableSlot(dev, 81, reinterpret_cast<void*>(&hkDrawPrimitive), reinterpret_cast<void**>(&o_DrawPrimitive));
    ok = ok && PatchVtableSlot(dev, 82, reinterpret_cast<void*>(&hkDrawIndexedPrimitive),
                               reinterpret_cast<void**>(&o_DrawIndexedPrimitive));
    ok = ok && PatchVtableSlot(dev, 83, reinterpret_cast<void*>(&hkDrawPrimitiveUP),
                               reinterpret_cast<void**>(&o_DrawPrimitiveUP));
    ok = ok && PatchVtableSlot(dev, 84, reinterpret_cast<void*>(&hkDrawIndexedPrimitiveUP),
                               reinterpret_cast<void**>(&o_DrawIndexedPrimitiveUP));
    g_depthHooksInstalled = ok;
    LogLine(ok ? "D3D9 depth hooks installed" : "WARN: D3D9 depth hooks could not be installed - the game's depth is not read");
}

// After the bridge came up: the capture on, and the device's automatic depth made readable.
void StartDepth(BridgeState* b, IDirect3DDevice9* dev, const D3DPRESENT_PARAMETERS& pp)
{
    if (b == nullptr || dev == nullptr)
        return;
    if (!DepthWanted())
    {
        LogLine("Dx9Depth: off ([SuperMotion] Dx9Depth=false)");
        return;
    }
    InstallDepthHooks(dev);
    if (g_depthHooksInstalled && b->depth.Begin(dev, pp.BackBufferWidth, pp.BackBufferHeight))
        b->depth.ReplaceAutoDepth(pp);
}

void CloseDepthRing(BridgeState* b)
{
    if (b == nullptr)
        return;
    if (b->ctrl != nullptr)
        InterlockedExchange(reinterpret_cast<volatile LONG*>(&b->ctrl->depthGeneration), 0);
    if (b->depthBase != nullptr)
    {
        UnmapViewOfFile(b->depthBase);
        b->depthBase = nullptr;
    }
    if (b->hDepthMap != nullptr)
    {
        CloseHandle(b->hDepthMap);
        b->hDepthMap = nullptr;
    }
    b->depthW = b->depthH = b->depthPitch = b->depthSlotBytes = 0;
    b->depthGen = 0;
}

bool EnsureDepthRing(BridgeState* b, UINT w, UINT h)
{
    if (b->depthBase != nullptr && b->depthW == w && b->depthH == h)
        return true;
    CloseDepthRing(b);
    if (b->ctrl == nullptr || w == 0 || h == 0)
        return false;

    const UINT pitch = (w * 2u + 3u) & ~3u; // R16_FLOAT rows
    const UINT slotBytes = pitch * h;
    const uint32_t gen = ++g_depthGenCounter;
    wchar_t name[128] = {};
    NodixFormatDepthName(GetCurrentProcessId(), gen, name, _countof(name));
    const UINT64 total = static_cast<UINT64>(slotBytes) * kNodixDx9RingSlots;
    b->hDepthMap = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, static_cast<DWORD>(total >> 32),
                                      static_cast<DWORD>(total & 0xFFFFFFFFu), name);
    if (b->hDepthMap == nullptr)
    {
        LogLine("WARN: Dx9Depth: the depth ring could not be made (err=%lu)", GetLastError());
        return false;
    }
    b->depthBase = static_cast<BYTE*>(MapViewOfFile(b->hDepthMap, FILE_MAP_ALL_ACCESS, 0, 0, static_cast<SIZE_T>(total)));
    if (b->depthBase == nullptr)
    {
        CloseHandle(b->hDepthMap);
        b->hDepthMap = nullptr;
        return false;
    }
    b->depthW = w;
    b->depthH = h;
    b->depthPitch = pitch;
    b->depthSlotBytes = slotBytes;
    b->depthGen = gen;

    b->ctrl->depthWidth = w;
    b->ctrl->depthHeight = h;
    b->ctrl->depthPitch = pitch;
    b->ctrl->depthSlotBytes = slotBytes;
    b->ctrl->depthInverted = b->depth.Inverted() ? 1u : 0u;
    for (UINT i = 0; i < kNodixDx9RingSlots; ++i)
        InterlockedExchange64(&b->ctrl->depthSeq[i], 0);
    MemoryBarrier();
    InterlockedExchange(reinterpret_cast<volatile LONG*>(&b->ctrl->depthGeneration), static_cast<LONG>(gen));
    LogLine("Dx9Depth: the game's depth goes to the host at %ux%u (ring %u)", w, h, gen);
    return true;
}

// At the game's Present, before the frame goes: this frame's depth into the ring slot of the frame (seq).
void PushDepthToHost(BridgeState* b, bool fresh, LONGLONG seq)
{
    if (!fresh || b->ctrl == nullptr)
        return;
    Dx9DepthCapture::Locked l {};
    if (!b->depth.LockRead(l))
        return;
    const auto t0 = std::chrono::steady_clock::now();
    if (EnsureDepthRing(b, l.w, l.h))
    {
        const uint32_t ringSlot = static_cast<uint32_t>(seq % kNodixDx9RingSlots);
        BYTE* dst = b->depthBase + static_cast<size_t>(ringSlot) * b->depthSlotBytes;
        const UINT rowBytes = l.w * 2u;
        if (l.pitch == b->depthPitch)
            std::memcpy(dst, l.bits, static_cast<size_t>(b->depthPitch) * l.h);
        else
            for (UINT y = 0; y < l.h; ++y)
                std::memcpy(dst + static_cast<size_t>(y) * b->depthPitch, l.bits + static_cast<size_t>(y) * l.pitch,
                            rowBytes);
        MemoryBarrier();
        InterlockedExchange64(&b->ctrl->depthSeq[ringSlot], seq);
        ++b->depthSent;
    }
    b->depth.AddCopyMs(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    b->depth.UnlockRead(l);
}

void ShutdownBridge(BridgeState* b)
{
    if (b == nullptr)
        return;
    NodixReleaseBridgeOwner(g_ownerClaim); // NODIX r139

    if (b->ctrl != nullptr)
    {
        InterlockedExchange(&b->ctrl->shutdownRequested, 1);
        InterlockedExchange(&b->ctrl->hostReady, 0);
    }
    if (b->hEvt != nullptr)
        SetEvent(b->hEvt);

    b->depth.End(); // NODIX r137
    CloseDepthRing(b);
    ReleaseD3D9BridgeSurfaces(b);
    CloseShmRing(b);

    if (b->hHostProcess != nullptr)
    {
        WaitForSingleObject(b->hHostProcess, 2000);
        CloseHandle(b->hHostProcess);
        b->hHostProcess = nullptr;
    }

    if (b->ctrl != nullptr)
    {
        UnmapViewOfFile(b->ctrl);
        b->ctrl = nullptr;
    }
    if (b->hCtrlMap != nullptr)
    {
        CloseHandle(b->hCtrlMap);
        b->hCtrlMap = nullptr;
    }
    if (b->hEvt != nullptr)
    {
        CloseHandle(b->hEvt);
        b->hEvt = nullptr;
    }

    delete b;
}

bool IsHostActive(BridgeState* b)
{
    if (b == nullptr || b->ctrl == nullptr || b->hHostProcess == nullptr)
        return false;
    if (WaitForSingleObject(b->hHostProcess, 0) != WAIT_TIMEOUT)
        return false;
    return InterlockedCompareExchange(&b->ctrl->hostReady, 0, 0) != 0;
}

void PushFrameToHost(BridgeState* b, IDirect3DDevice9* device)
{
    // NODIX r137: every Present ends the depth capture's frame (which depth is the scene's is chosen there).
    const bool depthFresh = b != nullptr && b->depth.IsActive() && b->depth.FinishFrame();
    if (!IsHostActive(b) || device == nullptr)
        return;
    if (depthFresh)
        PushDepthToHost(b, true, b->ctrl->producedSeq + 1);

    auto logPushFail = [&](const char* step, HRESULT hr) {
        if (b->pushFailLogs < 5)
        {
            ++b->pushFailLogs;
            LogLine("WARN: PushFrameToHost %s failed (hr=0x%08lX)", step, hr);
        }
    };

    if (b->useSharedTex && InterlockedCompareExchange(&b->ctrl->fallbackToShm, 0, 0) != 0)
    {
        LogLine("Host requested fallback from shared GPU texture to SHM ring");
        b->forceStretchToStaging = false;
        InitD3D9BridgeSurfaces(b);
    }

    IDirect3DSurface9* backBuffer = nullptr;
    const HRESULT bbHr = device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer);
    if (FAILED(bbHr) || backBuffer == nullptr)
    {
        logPushFail("GetBackBuffer", bbHr);
        return;
    }

    bool pushed = false;

    if (b->useSharedTex && b->sharedSurf != nullptr)
    {
        const HRESULT srHr = device->StretchRect(backBuffer, nullptr, b->sharedSurf, nullptr, D3DTEXF_NONE);
        if (SUCCEEDED(srHr))
        {
            if (b->eventQuery != nullptr)
            {
                b->eventQuery->Issue(D3DISSUE_END);
                b->eventQuery->GetData(nullptr, 0, D3DGETDATA_FLUSH);
            }
            const LONGLONG nextSeq = InterlockedIncrement64(&b->ctrl->producedSeq);
            if (b->hEvt != nullptr)
                SetEvent(b->hEvt);
            pushed = true;
            if (!b->loggedFirstPush)
            {
                b->loggedFirstPush = true;
                LogLine("First frame pushed to host (seq=%lld, sharedTex=1)", nextSeq);
            }
        }
        else
        {
            logPushFail("SharedTex StretchRect", srHr);
        }
    }
    else if (b->sysMemSurf != nullptr && b->shmBase != nullptr && b->ctrl->slotBytes > 0)
    {
        D3DSURFACE_DESC bbDesc {};
        const HRESULT descHr = backBuffer->GetDesc(&bbDesc);
        if (FAILED(descHr))
        {
            logPushFail("BackBuffer::GetDesc", descHr);
        }
        else
        {
            const bool directMatch = !b->forceStretchToStaging && bbDesc.MultiSampleType == D3DMULTISAMPLE_NONE &&
                                     bbDesc.Format == b->transferFormat && bbDesc.Width == b->width &&
                                     bbDesc.Height == b->height;

            bool gotSysMem = false;
            if (directMatch)
            {
                const HRESULT rtdHr = device->GetRenderTargetData(backBuffer, b->sysMemSurf);
                if (SUCCEEDED(rtdHr))
                {
                    gotSysMem = true;
                }
                else if (b->stagingRtSurf != nullptr)
                {
                    LogLine("WARN: Direct GetRenderTargetData(backBuffer) failed (hr=0x%08lX); switching to StretchRect staging fallback",
                            rtdHr);
                    b->forceStretchToStaging = true;
                }
                else
                {
                    logPushFail("GetRenderTargetData(direct)", rtdHr);
                }
            }

            if (!gotSysMem && (!directMatch || b->forceStretchToStaging))
            {
                if (b->stagingRtSurf == nullptr)
                {
                    logPushFail("stagingRtSurf missing", E_POINTER);
                }
                else
                {
                    const HRESULT srHr =
                        device->StretchRect(backBuffer, nullptr, b->stagingRtSurf, nullptr, D3DTEXF_NONE);
                    if (FAILED(srHr))
                    {
                        logPushFail("StretchRect(staging)", srHr);
                    }
                    else
                    {
                        const HRESULT rtdHr = device->GetRenderTargetData(b->stagingRtSurf, b->sysMemSurf);
                        if (FAILED(rtdHr))
                            logPushFail("GetRenderTargetData(staging)", rtdHr);
                        else
                            gotSysMem = true;
                    }
                }
            }

            if (gotSysMem)
            {
                D3DLOCKED_RECT lr {};
                const HRESULT lockHr = b->sysMemSurf->LockRect(&lr, nullptr, D3DLOCK_READONLY);
                if (FAILED(lockHr) || lr.pBits == nullptr)
                {
                    logPushFail("LockRect", lockHr);
                }
                else
                {
                    const LONGLONG nextSeq = b->ctrl->producedSeq + 1;
                    const uint32_t slotIdx = static_cast<uint32_t>(nextSeq % kNodixDx9RingSlots);
                    BYTE* dst = b->shmBase + static_cast<size_t>(slotIdx) * b->ctrl->slotBytes;
                    const BYTE* src = static_cast<const BYTE*>(lr.pBits);
                    const UINT dstPitch = b->ctrl->rowPitch;
                    const UINT srcPitch = static_cast<UINT>(lr.Pitch);
                    const UINT copyBytes = (dstPitch < srcPitch) ? dstPitch : srcPitch;

                    if (dstPitch == srcPitch && dstPitch == copyBytes)
                    {
                        std::memcpy(dst, src, static_cast<size_t>(copyBytes) * b->height);
                    }
                    else
                    {
                        for (UINT y = 0; y < b->height; ++y)
                            std::memcpy(dst + static_cast<size_t>(y) * dstPitch,
                                        src + static_cast<size_t>(y) * srcPitch, copyBytes);
                    }

                    b->sysMemSurf->UnlockRect();
                    MemoryBarrier();
                    InterlockedExchange64(&b->ctrl->producedSeq, nextSeq);
                    if (b->hEvt != nullptr)
                        SetEvent(b->hEvt);
                    pushed = true;
                    if (!b->loggedFirstPush)
                    {
                        b->loggedFirstPush = true;
                        LogLine("First frame pushed to host (seq=%lld, sharedTex=0, staging=%d)", nextSeq,
                                b->forceStretchToStaging ? 1 : 0);
                    }
                }
            }
        }
    }

    (void) pushed;
    backBuffer->Release();
}

HWND PreparePresentAndPush(IDirect3DDevice9* expectedDevice, IDirect3DSwapChain9* expectedSwapChain, bool isSwapChain,
                           const char* apiName, bool& outIsFirstCall)
{
    outIsFirstCall = false;
    HWND borderlessHwnd = nullptr;
    EnterCriticalSection(&g_bridgeCs);
    BridgeState* b = g_bridge;
    const bool matches =
        (b != nullptr) && (isSwapChain ? (b->primarySwapChain == expectedSwapChain) : (b->device == expectedDevice));
    if (matches)
    {
        if (b->pendingBorderless)
        {
            b->pendingBorderless = false;
            borderlessHwnd = b->gameHwnd;
        }

        const bool hostActive = IsHostActive(b);
        if (!b->loggedFirstPresent)
        {
            b->loggedFirstPresent = true;
            outIsFirstCall = true;
            LogLine("First %s entry (device=0x%p, swapChain=0x%p, hostActive=%d, tid=%lu)", apiName,
                    static_cast<void*>(b->device), static_cast<void*>(b->primarySwapChain), hostActive ? 1 : 0,
                    GetCurrentThreadId());
        }

        if (hostActive)
            PushFrameToHost(b, b->device);
    }
    LeaveCriticalSection(&g_bridgeCs);
    return borderlessHwnd;
}

void LogFirstPresentTargetCall(const char* apiName, void* thisPtr, void* targetFn, CONST RECT* pSrc, CONST RECT* pDst,
                               HWND hDestOverride, CONST RGNDATA* pDirty, DWORD dwFlags)
{
    wchar_t modBuf[128] = {};
    FormatAddressModule(targetFn, modBuf, _countof(modBuf));
    LogLine("Calling o_%s(This=0x%p, target=0x%p [%ls], src=0x%p, dst=0x%p, hDest=0x%p, dirty=0x%p, flags=0x%08lX, tid=%lu)",
            apiName, thisPtr, targetFn, modBuf, static_cast<const void*>(pSrc), static_cast<const void*>(pDst),
            static_cast<void*>(hDestOverride), static_cast<const void*>(pDirty), dwFlags, GetCurrentThreadId());
}

void RecordPresentResult(IDirect3DDevice9* expectedDevice, IDirect3DSwapChain9* expectedSwapChain, bool isSwapChain,
                         const char* apiName, HRESULT hr)
{
    EnterCriticalSection(&g_bridgeCs);
    BridgeState* b = g_bridge;
    const bool matches =
        (b != nullptr) && (isSwapChain ? (b->primarySwapChain == expectedSwapChain) : (b->device == expectedDevice));
    if (matches)
    {
        if (!b->loggedFirstPresentResult)
        {
            b->loggedFirstPresentResult = true;
            LogLine("First %s returned hr=0x%08lX", apiName, hr);
        }
        if (FAILED(hr) && b->presentFailLogs < 5)
        {
            ++b->presentFailLogs;
            LogLine("WARN: %s failed (hr=0x%08lX)", apiName, hr);
        }
    }
    LeaveCriticalSection(&g_bridgeCs);
}

void LogPresentCaller(const char* tag, void* thisPtr, void* retAddr, size_t slot, void* original)
{
    static volatile LONG logs = 0;
    if (InterlockedIncrement(&logs) > 12)
        return;
    wchar_t callerMod[128] = {}, slotMod[128] = {}, origMod[128] = {};
    void* slotFn = nullptr;
    if (thisPtr != nullptr)
        slotFn = (*reinterpret_cast<void***>(thisPtr))[slot];
    FormatAddressModule(retAddr, callerMod, _countof(callerMod));
    FormatAddressModule(slotFn, slotMod, _countof(slotMod));
    FormatAddressModule(original, origMod, _countof(origMod));
    const BYTE* code = static_cast<const BYTE*>(original);
    LogLine("%s: caller=%ls, vtable[%u]=%ls, original=%ls bytes=%02X %02X %02X %02X %02X", tag, callerMod,
            static_cast<unsigned>(slot), slotMod, origMod, code ? code[0] : 0, code ? code[1] : 0, code ? code[2] : 0,
            code ? code[3] : 0, code ? code[4] : 0);
}

HRESULT WINAPI hkSwapChainPresent(IDirect3DSwapChain9* This, CONST RECT* pSourceRect, CONST RECT* pDestRect,
                                  HWND hDestWindowOverride, CONST RGNDATA* pDirtyRegion, DWORD dwFlags)
{
    LogPresentCaller(g_swapChainPresentDepth > 0 ? "SwapChain::Present (re-entrant)" : "SwapChain::Present", This,
                     _ReturnAddress(), 3, reinterpret_cast<void*>(o_SwapChainPresent));
    const PFN_SwapChainPresent realSwapChainPresent = t_SwapChainPresent != nullptr ? t_SwapChainPresent : o_SwapChainPresent;
    if (g_inDevicePresent)
        return realSwapChainPresent(This, pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion, dwFlags);

    if (g_swapChainPresentDepth > 0)
    {
        static bool loggedReentrant = false;
        if (!loggedReentrant)
        {
            loggedReentrant = true;
            LogLine("WARN: Re-entrant SwapChain::Present detected (depth=%d, This=0x%p)%s", g_swapChainPresentDepth,
                    static_cast<void*>(This), k_SwapChainPresent != nullptr ? " - d3d9's own Present is called" : "");
        }
        // NODIX r139b: d3d9's own code - the "original" may be an overlay's hook that leads back here
        return (k_SwapChainPresent != nullptr ? k_SwapChainPresent : realSwapChainPresent)(
            This, pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion, dwFlags);
    }

    struct DepthGuard
    {
        int& depth;
        explicit DepthGuard(int& d) : depth(d) { ++depth; }
        ~DepthGuard() { --depth; }
    } depthGuard(g_swapChainPresentDepth);

    bool isFirst = false;
    HWND borderlessHwnd = PreparePresentAndPush(nullptr, This, true, "SwapChain::Present", isFirst);
    if (isFirst)
        LogFirstPresentTargetCall("SwapChain::Present", This, reinterpret_cast<void*>(o_SwapChainPresent),
                                  pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion, dwFlags);

    HRESULT hr;
    {
        ScopedVtableOriginal original(This, 3, reinterpret_cast<void*>(o_SwapChainPresent),
                                      reinterpret_cast<void*>(&hkSwapChainPresent));
        hr = (t_SwapChainPresent != nullptr ? t_SwapChainPresent : o_SwapChainPresent)(
            This, pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion, dwFlags);
    }
    RecordPresentResult(nullptr, This, true, "SwapChain::Present", hr);
    if (SUCCEEDED(hr) && borderlessHwnd != nullptr)
        ApplyBorderlessFullscreen(borderlessHwnd);
    return hr;
}

HRESULT WINAPI hkDevicePresent(IDirect3DDevice9* This, CONST RECT* pSourceRect, CONST RECT* pDestRect,
                               HWND hDestWindowOverride, CONST RGNDATA* pDirtyRegion)
{
    NodixReentry entry(t_presentEntry, This);
    if (entry.depth >= 2)
    {
        static LONG told = 0;
        TellHookLoop("Device::Present", told, k_Present != nullptr);
        if (k_Present != nullptr) // (the outer call pushed the frame)
            return k_Present(This, pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion);
    }
    LogPresentCaller("Device::Present", This, _ReturnAddress(), 17, reinterpret_cast<void*>(o_Present));
    bool isFirst = false;
    HWND borderlessHwnd = PreparePresentAndPush(This, nullptr, false, "Device::Present", isFirst);
    if (isFirst)
        LogFirstPresentTargetCall("Device::Present", This, reinterpret_cast<void*>(o_Present), pSourceRect, pDestRect,
                                  hDestWindowOverride, pDirtyRegion, 0ul);

    g_inDevicePresent = true;
    HRESULT hr;
    {
        ScopedVtableOriginal original(This, 17, reinterpret_cast<void*>(o_Present),
                                      reinterpret_cast<void*>(&hkDevicePresent));
        hr = (t_Present != nullptr ? t_Present : o_Present)(This, pSourceRect, pDestRect, hDestWindowOverride,
                                                            pDirtyRegion);
    }
    g_inDevicePresent = false;
    RecordPresentResult(This, nullptr, false, "Device::Present", hr);
    if (SUCCEEDED(hr) && borderlessHwnd != nullptr)
        ApplyBorderlessFullscreen(borderlessHwnd);
    return hr;
}

HRESULT WINAPI hkDevicePresentEx(IDirect3DDevice9Ex* This, CONST RECT* pSourceRect, CONST RECT* pDestRect,
                                 HWND hDestWindowOverride, CONST RGNDATA* pDirtyRegion, DWORD dwFlags)
{
    NodixReentry entry(t_presentExEntry, This);
    if (entry.depth >= 2)
    {
        static LONG told = 0;
        TellHookLoop("Device::PresentEx", told, k_PresentEx != nullptr);
        if (k_PresentEx != nullptr)
            return k_PresentEx(This, pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion, dwFlags);
    }
    bool isFirst = false;
    HWND borderlessHwnd = PreparePresentAndPush(This, nullptr, false, "Device::PresentEx", isFirst);
    if (isFirst)
        LogFirstPresentTargetCall("Device::PresentEx", This, reinterpret_cast<void*>(o_PresentEx), pSourceRect,
                                  pDestRect, hDestWindowOverride, pDirtyRegion, dwFlags);

    g_inDevicePresent = true;
    HRESULT hr;
    {
        ScopedVtableOriginal original(This, 121, reinterpret_cast<void*>(o_PresentEx),
                                      reinterpret_cast<void*>(&hkDevicePresentEx));
        hr = (t_PresentEx != nullptr ? t_PresentEx : o_PresentEx)(This, pSourceRect, pDestRect, hDestWindowOverride,
                                                                  pDirtyRegion, dwFlags);
    }
    g_inDevicePresent = false;
    RecordPresentResult(This, nullptr, false, "Device::PresentEx", hr);
    if (SUCCEEDED(hr) && borderlessHwnd != nullptr)
        ApplyBorderlessFullscreen(borderlessHwnd);
    return hr;
}

void HookPrimarySwapChain(BridgeState* b, IDirect3DDevice9* dev)
{
    if (b == nullptr || dev == nullptr)
        return;

    b->primarySwapChain = nullptr;
    IDirect3DSwapChain9* sc0 = nullptr;
    if (SUCCEEDED(dev->GetSwapChain(0, &sc0)) && sc0 != nullptr)
    {
        if (k_SwapChainPresent == nullptr) // NODIX r139b
            k_SwapChainPresent = reinterpret_cast<PFN_SwapChainPresent>(CleanD3D9Entry(sc0, 3, "SwapChain::Present (d3d9.dll file)"));
        PatchVtableSlot(sc0, 3, reinterpret_cast<void*>(&hkSwapChainPresent),
                        reinterpret_cast<void**>(&o_SwapChainPresent));
        if (t_SwapChainPresent == nullptr)
            t_SwapChainPresent = reinterpret_cast<PFN_SwapChainPresent>(
                MakeEntryTrampoline(reinterpret_cast<void*>(o_SwapChainPresent), "SwapChain::Present"));
        b->primarySwapChain = sc0;
        wchar_t modBuf[128] = {};
        FormatAddressModule(reinterpret_cast<void*>(o_SwapChainPresent), modBuf, _countof(modBuf));
        LogLine("Hooked primary SwapChain=0x%p (o_SwapChainPresent=0x%p [%ls])", static_cast<void*>(sc0),
                reinterpret_cast<void*>(o_SwapChainPresent), modBuf);
        sc0->Release();
    }
}

HRESULT FinalizeDeviceReset(BridgeState* b, IDirect3DDevice9* dev, D3DPRESENT_PARAMETERS* pPresentationParameters,
                          const D3DPRESENT_PARAMETERS& callerCopy, const D3DPRESENT_PARAMETERS& localPP,
                          HWND gameHwnd, UINT interval, bool fullscreen, HRESULT hr, const char* apiName)
{
    if (FAILED(hr))
    {
        LogLine("ERROR: %s failed (hr=0x%08lX, req=%ux%u, fmt=%u, windowed=%d)", apiName, hr, localPP.BackBufferWidth,
                localPP.BackBufferHeight, static_cast<unsigned>(localPP.BackBufferFormat), localPP.Windowed ? 1 : 0);
        return hr;
    }

    *pPresentationParameters = localPP;
    pPresentationParameters->Windowed = callerCopy.Windowed;
    pPresentationParameters->hDeviceWindow = callerCopy.hDeviceWindow;

    b->gameHwnd = gameHwnd;
    b->width = localPP.BackBufferWidth;
    b->height = localPP.BackBufferHeight;
    b->presentationInterval = interval;
    b->isFullscreen = fullscreen;
    b->pendingBorderless = fullscreen;
    b->forceStretchToStaging = false;
    b->loggedFirstPresent = false;
    b->loggedFirstPresentResult = false;
    b->loggedFirstPush = false;
    b->pushFailLogs = 0;
    b->presentFailLogs = 0;
    if (b->ctrl != nullptr)
    {
        b->ctrl->gameHwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(gameHwnd));
        b->ctrl->presentationInterval = interval;
        b->ctrl->isFullscreen = fullscreen ? 1u : 0u;
    }

    HookPrimarySwapChain(b, dev);
    InitD3D9BridgeSurfaces(b);
    if (b->hEvt != nullptr)
        SetEvent(b->hEvt);
    LogLine("%s succeeded (%ux%u, fullscreen=%d)", apiName, b->width, b->height, fullscreen ? 1 : 0);
    return hr;
}

// NODIX r139b: one line in the log the first time a hook ends a loop
void TellHookLoop(const char* name, LONG& told, bool haveClean)
{
    if (InterlockedExchange(&told, 1) == 0)
        LogLine("WARN: %s came back into itself on one thread - a loop between hooks (an overlay's and ours); %s", name,
                haveClean ? "d3d9's own function is called once here, the loop ends"
                          : "d3d9's own function is not known, the call goes on as before");
}

HRESULT WINAPI hkDeviceReset(IDirect3DDevice9* This, D3DPRESENT_PARAMETERS* pPresentationParameters)
{
    NodixReentry entry(t_resetEntry, This);
    if (entry.depth >= 2)
    {
        static LONG told = 0;
        TellHookLoop("Device::Reset", told, c_Reset != nullptr);
        if (c_Reset != nullptr) // (the outer call does the bridge's part)
            return c_Reset(This, pPresentationParameters);
    }
    EnterCriticalSection(&g_bridgeCs);
    BridgeState* b = g_bridge;
    if (b == nullptr || b->device != This || pPresentationParameters == nullptr)
    {
        LeaveCriticalSection(&g_bridgeCs);
        return o_Reset(This, pPresentationParameters);
    }

    const D3DPRESENT_PARAMETERS callerCopy = *pPresentationParameters;
    D3DPRESENT_PARAMETERS localPP = *pPresentationParameters;
    HWND gameHwnd = localPP.hDeviceWindow != nullptr ? localPP.hDeviceWindow : b->gameHwnd;
    UINT newW = localPP.BackBufferWidth;
    UINT newH = localPP.BackBufferHeight;
    ResolveWindowSize(gameHwnd, newW, newH);
    const UINT interval = localPP.PresentationInterval;
    const bool fullscreen = !callerCopy.Windowed;

    b->inReset = true; // NODIX r139b (see hkDeviceRelease)
    ReleaseD3D9BridgeSurfaces(b);
    b->primarySwapChain = nullptr;
    PrepareWindowedPP(localPP, gameHwnd, newW, newH);

    b->depth.OnBeforeReset(); // NODIX r137 (our default-pool depth let go of before the Reset)
    const HRESULT hr = o_Reset(This, &localPP);
    if (SUCCEEDED(hr))
        b->depth.OnAfterReset(localPP, localPP.BackBufferWidth, localPP.BackBufferHeight); // NODIX r137
    FinalizeDeviceReset(b, This, pPresentationParameters, callerCopy, localPP, gameHwnd, interval, fullscreen, hr,
                        "Device::Reset");
    b->inReset = false;
    LeaveCriticalSection(&g_bridgeCs);
    return hr;
}

HRESULT WINAPI hkDeviceResetEx(IDirect3DDevice9Ex* This, D3DPRESENT_PARAMETERS* pPresentationParameters,
                               D3DDISPLAYMODEEX* pFullscreenDisplayMode)
{
    NodixReentry entry(t_resetExEntry, This);
    if (entry.depth >= 2)
    {
        static LONG told = 0;
        TellHookLoop("Device::ResetEx", told, c_ResetEx != nullptr);
        if (c_ResetEx != nullptr)
            return c_ResetEx(This, pPresentationParameters, pFullscreenDisplayMode);
    }
    EnterCriticalSection(&g_bridgeCs);
    BridgeState* b = g_bridge;
    if (b == nullptr || b->device != This || pPresentationParameters == nullptr)
    {
        LeaveCriticalSection(&g_bridgeCs);
        return o_ResetEx(This, pPresentationParameters, pFullscreenDisplayMode);
    }

    const D3DPRESENT_PARAMETERS callerCopy = *pPresentationParameters;
    D3DPRESENT_PARAMETERS localPP = *pPresentationParameters;
    HWND gameHwnd = localPP.hDeviceWindow != nullptr ? localPP.hDeviceWindow : b->gameHwnd;
    UINT newW = localPP.BackBufferWidth;
    UINT newH = localPP.BackBufferHeight;
    ResolveWindowSize(gameHwnd, newW, newH);
    const UINT interval = localPP.PresentationInterval;
    const bool fullscreen = !callerCopy.Windowed;

    b->inReset = true; // NODIX r139b (see hkDeviceRelease)
    ReleaseD3D9BridgeSurfaces(b);
    b->primarySwapChain = nullptr;
    PrepareWindowedPP(localPP, gameHwnd, newW, newH);

    b->depth.OnBeforeReset(); // NODIX r137 (our default-pool depth let go of before the Reset)
    const HRESULT hr = o_ResetEx(This, &localPP, nullptr);
    if (SUCCEEDED(hr))
        b->depth.OnAfterReset(localPP, localPP.BackBufferWidth, localPP.BackBufferHeight); // NODIX r137
    FinalizeDeviceReset(b, This, pPresentationParameters, callerCopy, localPP, gameHwnd, interval, fullscreen, hr,
                        "Device::ResetEx");
    b->inReset = false;
    LeaveCriticalSection(&g_bridgeCs);
    return hr;
}

// The bridge's own objects hold the device, so its end is seen here: when what is left is only ours, the bridge goes.
// NODIX r139b: Release entered again for the same device on the same thread is a loop between hooks (Tomb Raider 2013's
// dxgi Release with Steam's and Epic's overlays): d3d9's own Release is called once - one reference, as the game asked.
ULONG WINAPI hkDeviceRelease(IDirect3DDevice9* This)
{
    NodixReentry entry(t_releaseEntry, This);
    if (entry.depth >= 2)
    {
        // Entered again inside our own Release of this device: the outer call does the bridge's part. From our own
        // code (the depth capture letting go of what it held) it is no loop; from anywhere else it is one, and only
        // d3d9's own Release ends it.
        void* caller = _ReturnAddress();
        HMODULE from = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(caller), &from);
        if (from != g_selfModule && from != g_real.mod)
        {
            static LONG told = 0;
            if (told == 0)
            {
                wchar_t callerMod[128] = {};
                FormatAddressModule(caller, callerMod, _countof(callerMod));
                LogLine("Device::Release entered again from %ls", callerMod);
            }
            TellHookLoop("Device::Release", told, c_DeviceRelease != nullptr);
        }
        return (c_DeviceRelease != nullptr ? c_DeviceRelease : o_DeviceRelease)(This);
    }
    EnterCriticalSection(&g_bridgeCs);
    // NODIX r139b: not while the bridge's objects are let go of for a Reset (their count is 0 then, and the device
    // looked as if only the game's last reference were left: the bridge was shut down inside the Reset and the Reset
    // went on with freed state - a crash on every Reset of a bridged DX9 game)
    if (g_bridge != nullptr && g_bridge->device == This && !g_bridge->inReset)
    {
        This->AddRef();
        LONG cur = static_cast<LONG>(o_DeviceRelease(This));
        // NODIX r137: what is left may be only the depth capture's own objects (each holds the device; a texture and
        // its surface count once, so this is at most one too many): the capture ends, and the count is taken again.
        if (g_bridge->depth.IsActive() &&
            cur <= 1 + g_bridge->bridgeOwnedRefs + static_cast<LONG>(g_bridge->depth.HeldObjects()))
        {
            g_bridge->depth.End();
            cur = ProbeDeviceRefCount(This);
        }
        if (g_bridge != nullptr && cur <= 1 + g_bridge->bridgeOwnedRefs)
        {
            wchar_t callerMod[128] = {};
            FormatAddressModule(_ReturnAddress(), callerMod, _countof(callerMod));
            const LONG ours = g_bridge->bridgeOwnedRefs;
            BridgeState* toFree = g_bridge;
            g_bridge = nullptr;
            toFree->primarySwapChain = nullptr;
            ShutdownBridge(toFree);
            LogLine("Device released cleanly (count %ld, ours %ld, from %ls); bridge shut down", cur, ours, callerMod);
        }
    }
    LeaveCriticalSection(&g_bridgeCs);

    return o_DeviceRelease(This);
}

void InstallDeviceVtableHooks(BridgeState* b)
{
    if (b == nullptr || b->device == nullptr)
        return;

    // NODIX r139b: the loop breaker's targets - d3d9's own functions (D3D9OwnEntry), whatever is in the vtable now
    if (c_DeviceRelease == nullptr)
    {
        const size_t slots = b->isEx ? 134 : 119; // IDirect3DDevice9(Ex)'s methods
        c_DeviceRelease = reinterpret_cast<PFN_DeviceRelease>(D3D9OwnEntry(b->device, 2, slots));
        c_Reset = reinterpret_cast<PFN_Reset>(D3D9OwnEntry(b->device, 16, slots));
        k_Present = reinterpret_cast<PFN_Present>(CleanD3D9Entry(b->device, 17, "Device::Present (d3d9's own)", slots));
        if (b->isEx)
        {
            c_ResetEx = reinterpret_cast<PFN_ResetEx>(D3D9OwnEntry(b->device, 132, slots));
            k_PresentEx = reinterpret_cast<PFN_PresentEx>(CleanD3D9Entry(b->device, 121, "Device::PresentEx (d3d9's own)", slots));
        }
        void** vt = *reinterpret_cast<void***>(b->device);
        LogLine("d3d9's own Release=0x%p (vtable now 0x%p), Reset=0x%p (now 0x%p), Present=0x%p (now 0x%p)%s",
                reinterpret_cast<void*>(c_DeviceRelease), vt[2], reinterpret_cast<void*>(c_Reset), vt[16],
                reinterpret_cast<void*>(k_Present), vt[17],
                c_DeviceRelease == nullptr ? " - not readable, hook loops are not ended" : "");
    }

    PatchVtableSlot(b->device, 2, reinterpret_cast<void*>(&hkDeviceRelease),
                    reinterpret_cast<void**>(&o_DeviceRelease));
    PatchVtableSlot(b->device, 16, reinterpret_cast<void*>(&hkDeviceReset), reinterpret_cast<void**>(&o_Reset));
    PatchVtableSlot(b->device, 17, reinterpret_cast<void*>(&hkDevicePresent), reinterpret_cast<void**>(&o_Present));
    if (t_Present == nullptr)
        t_Present = reinterpret_cast<PFN_Present>(MakeEntryTrampoline(reinterpret_cast<void*>(o_Present), "Device::Present"));

    wchar_t presMod[128] = {};
    FormatAddressModule(reinterpret_cast<void*>(o_Present), presMod, _countof(presMod));
    LogLine("Hooked Device=0x%p (o_Present=0x%p [%ls])", static_cast<void*>(b->device),
            reinterpret_cast<void*>(o_Present), presMod);

    if (b->isEx)
    {
        PatchVtableSlot(b->device, 121, reinterpret_cast<void*>(&hkDevicePresentEx),
                        reinterpret_cast<void**>(&o_PresentEx));
        if (t_PresentEx == nullptr)
            t_PresentEx = reinterpret_cast<PFN_PresentEx>(
                MakeEntryTrampoline(reinterpret_cast<void*>(o_PresentEx), "Device::PresentEx"));
        PatchVtableSlot(b->device, 132, reinterpret_cast<void*>(&hkDeviceResetEx),
                        reinterpret_cast<void**>(&o_ResetEx));
        wchar_t presExMod[128] = {};
        FormatAddressModule(reinterpret_cast<void*>(o_PresentEx), presExMod, _countof(presExMod));
        LogLine("Hooked DeviceEx (o_PresentEx=0x%p [%ls])", reinterpret_cast<void*>(o_PresentEx), presExMod);
    }

    HookPrimarySwapChain(b, b->device);
}

bool SetupBridgeForNewDevice(IDirect3DDevice9* dev, HWND gameHwnd, UINT width, UINT height, UINT interval, bool isEx,
                             bool isFullscreen)
{
    // NODIX r139: one bridge per process - the DXGI proxy may already bridge this game (a DX10 / DX11 game that also
    // makes a D3D9 device)
    g_ownerClaim = NodixClaimBridgeOwner();
    if (g_ownerClaim == nullptr)
    {
        LogLine("The DXGI proxy already bridges this game - this D3D9 device is left as it is");
        return false;
    }

    auto* b = new BridgeState();
    b->device = dev;
    b->gameHwnd = gameHwnd;
    b->width = width;
    b->height = height;
    b->presentationInterval = interval;
    b->isEx = isEx;
    b->isFullscreen = isFullscreen;
    b->pendingBorderless = isFullscreen;

    const DWORD pid = GetCurrentProcessId();
    wchar_t ctrlName[128] = {};
    wchar_t evtName[128] = {};
    NodixFormatCtrlName(pid, ctrlName, _countof(ctrlName));
    NodixFormatEventName(pid, evtName, _countof(evtName));

    b->hEvt = CreateEventW(nullptr, FALSE, FALSE, evtName);
    b->hCtrlMap = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(NodixDx9Ctrl), ctrlName);
    if (b->hCtrlMap == nullptr || b->hEvt == nullptr)
    {
        LogLine("ERROR: Failed to create IPC objects (err=%lu)", GetLastError());
        ShutdownBridge(b);
        return false;
    }

    b->ctrl = static_cast<NodixDx9Ctrl*>(MapViewOfFile(b->hCtrlMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(NodixDx9Ctrl)));
    if (b->ctrl == nullptr)
    {
        LogLine("ERROR: MapViewOfFile(ctrl) failed (err=%lu)", GetLastError());
        ShutdownBridge(b);
        return false;
    }

    std::memset(b->ctrl, 0, sizeof(NodixDx9Ctrl));
    b->ctrl->magic = kNodixDx9IpcMagic;
    b->ctrl->version = kNodixDx9IpcVersion;
    b->ctrl->gamePid = pid;
    b->ctrl->gameHwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(gameHwnd));
    b->ctrl->width = width;
    b->ctrl->height = height;
    b->ctrl->presentationInterval = interval;
    b->ctrl->isEx = isEx ? 1u : 0u;
    b->ctrl->isFullscreen = isFullscreen ? 1u : 0u;
    wcsncpy_s(b->ctrl->gameExe, _countof(b->ctrl->gameExe), g_gameExeName.c_str(), _TRUNCATE);

    InstallDeviceVtableHooks(b);

    if (!InitD3D9BridgeSurfaces(b))
    {
        ShutdownBridge(b);
        return false;
    }

    g_bridge = b;
    LaunchHost64(b);
    return true;
}

bool ShouldBridge(D3DDEVTYPE deviceType, HWND hFocusWindow, const D3DPRESENT_PARAMETERS* pp, HWND& outGameHwnd,
                  UINT& outW, UINT& outH, const char*& outRejectReason)
{
    if (g_inCreateDevice)
    {
        outRejectReason = "nested_create_device";
        return false;
    }
    if (pp == nullptr)
    {
        outRejectReason = "null_pp";
        return false;
    }
    if (deviceType == D3DDEVTYPE_NULLREF)
    {
        outRejectReason = "nullref_device";
        return false;
    }
    if (g_bridge != nullptr)
    {
        outRejectReason = "bridge_already_active";
        return false;
    }
    if (NodixBridgeOwnerTaken()) // NODIX r139: the DXGI proxy bridges this game
    {
        outRejectReason = "dxgi_bridge_active";
        return false;
    }

    outGameHwnd = (pp->hDeviceWindow != nullptr) ? pp->hDeviceWindow : hFocusWindow;
    if (outGameHwnd == nullptr || !IsWindow(outGameHwnd))
    {
        outRejectReason = "invalid_hwnd";
        return false;
    }

    outW = pp->BackBufferWidth;
    outH = pp->BackBufferHeight;
    ResolveWindowSize(outGameHwnd, outW, outH);
    if (outW < 256 || outH < 256)
    {
        outRejectReason = "size_too_small";
        return false;
    }

    outRejectReason = nullptr;
    return true;
}

void CleanupStaleBridgeIfWindowGone()
{
    BridgeState* stale = nullptr;
    EnterCriticalSection(&g_bridgeCs);
    if (g_bridge != nullptr && !IsWindow(g_bridge->gameHwnd))
    {
        LogLine("Previous bridged gameHwnd 0x%p is no longer valid; shutting down stale bridge",
                static_cast<void*>(g_bridge->gameHwnd));
        stale = g_bridge;
        g_bridge = nullptr;
        stale->primarySwapChain = nullptr;
    }
    LeaveCriticalSection(&g_bridgeCs);

    if (stale != nullptr)
        ShutdownBridge(stale);
}

void LogCreateDeviceRequest(const char* apiName, UINT Adapter, D3DDEVTYPE DeviceType, HWND hFocusWindow,
                            DWORD BehaviorFlags, const D3DPRESENT_PARAMETERS* pp)
{
    const DWORD curTid = GetCurrentThreadId();
    if (pp != nullptr)
    {
        HWND targetWnd = (pp->hDeviceWindow != nullptr) ? pp->hDeviceWindow : hFocusWindow;
        RECT rc {};
        POINT tl {};
        LONG_PTR style = 0;
        LONG_PTR exStyle = 0;
        DWORD wndTid = 0;
        if (targetWnd != nullptr && IsWindow(targetWnd))
        {
            GetClientRect(targetWnd, &rc);
            ClientToScreen(targetWnd, &tl);
            style = GetWindowLongPtrW(targetWnd, GWL_STYLE);
            exStyle = GetWindowLongPtrW(targetWnd, GWL_EXSTYLE);
            wndTid = GetWindowThreadProcessId(targetWnd, nullptr);
        }
        LogLine("%s request: adapter=%u, type=%u, flags=0x%08lX, %ux%u, fmt=%u, bbCount=%u, swap=%u, msaa=%u, win=%d, autoDS=%d, dsFmt=%u, ppFlags=0x%08lX, hz=%u, interval=0x%08lX, focus=0x%p, devWnd=0x%p",
                apiName, Adapter, static_cast<unsigned>(DeviceType), BehaviorFlags, pp->BackBufferWidth,
                pp->BackBufferHeight, static_cast<unsigned>(pp->BackBufferFormat), pp->BackBufferCount,
                static_cast<unsigned>(pp->SwapEffect), static_cast<unsigned>(pp->MultiSampleType),
                pp->Windowed ? 1 : 0, pp->EnableAutoDepthStencil ? 1 : 0,
                static_cast<unsigned>(pp->AutoDepthStencilFormat), pp->Flags, pp->FullScreen_RefreshRateInHz,
                pp->PresentationInterval, static_cast<void*>(hFocusWindow), static_cast<void*>(pp->hDeviceWindow));
        LogLine("%s window 0x%p: client=(%ldx%ld at %ld,%ld), style=0x%08lX, exStyle=0x%08lX, wndTid=%lu, curTid=%lu",
                apiName, static_cast<void*>(targetWnd), rc.right - rc.left, rc.bottom - rc.top, tl.x, tl.y,
                static_cast<unsigned long>(style), static_cast<unsigned long>(exStyle), wndTid, curTid);
    }
    else
    {
        LogLine("%s request: adapter=%u, type=%u, flags=0x%08lX, pp=null, focus=0x%p, curTid=%lu", apiName, Adapter,
                static_cast<unsigned>(DeviceType), BehaviorFlags, static_cast<void*>(hFocusWindow), curTid);
    }
}

HRESULT WINAPI hkCreateDevice(IDirect3D9* This, UINT Adapter, D3DDEVTYPE DeviceType, HWND hFocusWindow,
                              DWORD BehaviorFlags, D3DPRESENT_PARAMETERS* pPresentationParameters,
                              IDirect3DDevice9** ppReturnedDeviceInterface)
{
    LogCreateDeviceRequest("CreateDevice", Adapter, DeviceType, hFocusWindow, BehaviorFlags, pPresentationParameters);
    CleanupStaleBridgeIfWindowGone();

    HWND gameHwnd = nullptr;
    UINT width = 0;
    UINT height = 0;
    const char* rejectReason = nullptr;

    EnterCriticalSection(&g_bridgeCs);
    const bool wantBridge =
        (ppReturnedDeviceInterface != nullptr) &&
        ShouldBridge(DeviceType, hFocusWindow, pPresentationParameters, gameHwnd, width, height, rejectReason);
    LeaveCriticalSection(&g_bridgeCs);

    if (!wantBridge)
    {
        LogLine("CreateDevice not bridged (reason=%s)",
                rejectReason != nullptr ? rejectReason : "null_out_device_ptr");
    }
    else
    {
        const D3DPRESENT_PARAMETERS callerCopy = *pPresentationParameters;
        D3DPRESENT_PARAMETERS localPP = *pPresentationParameters;
        const bool wasFullscreen = !callerCopy.Windowed;

        PrepareWindowedPP(localPP, gameHwnd, width, height);

        g_inCreateDevice = true;
        const HRESULT hr =
            o_CreateDevice(This, Adapter, DeviceType, hFocusWindow, BehaviorFlags, &localPP, ppReturnedDeviceInterface);
        g_inCreateDevice = false;

        if (FAILED(hr) || *ppReturnedDeviceInterface == nullptr)
        {
            LogLine("ERROR: Bridged o_CreateDevice failed (hr=0x%08lX, %ux%u, fmt=%u)", hr, localPP.BackBufferWidth,
                    localPP.BackBufferHeight, static_cast<unsigned>(localPP.BackBufferFormat));
        }
        else
        {
            IDirect3DDevice9Ex* devEx = nullptr;
            bool isEx = false;
            if (SUCCEEDED((*ppReturnedDeviceInterface)->QueryInterface(IID_PPV_ARGS(&devEx))) && devEx != nullptr)
            {
                isEx = true;
                devEx->Release();
            }

            EnterCriticalSection(&g_bridgeCs);
            const bool ok = SetupBridgeForNewDevice(*ppReturnedDeviceInterface, gameHwnd, localPP.BackBufferWidth,
                                                    localPP.BackBufferHeight, callerCopy.PresentationInterval, isEx,
                                                    wasFullscreen);
            if (ok)
                StartDepth(g_bridge, *ppReturnedDeviceInterface, localPP); // NODIX r137
            LeaveCriticalSection(&g_bridgeCs);

            if (ok)
            {
                *pPresentationParameters = localPP;
                pPresentationParameters->Windowed = callerCopy.Windowed;
                pPresentationParameters->hDeviceWindow = callerCopy.hDeviceWindow;
                LogLine("CreateDevice bridged (%ux%u, ex=%d, fullscreen=%d)", localPP.BackBufferWidth,
                        localPP.BackBufferHeight, isEx ? 1 : 0, wasFullscreen ? 1 : 0);
                return hr;
            }

            LogLine("ERROR: SetupBridgeForNewDevice failed; falling back to unbridged CreateDevice");
            (*ppReturnedDeviceInterface)->Release();
            *ppReturnedDeviceInterface = nullptr;
        }
    }

    g_inCreateDevice = true;
    const HRESULT fallbackHr = o_CreateDevice(This, Adapter, DeviceType, hFocusWindow, BehaviorFlags,
                                              pPresentationParameters, ppReturnedDeviceInterface);
    g_inCreateDevice = false;
    LogLine("CreateDevice fallback returned hr=0x%08lX", fallbackHr);
    return fallbackHr;
}

HRESULT WINAPI hkCreateDeviceEx(IDirect3D9Ex* This, UINT Adapter, D3DDEVTYPE DeviceType, HWND hFocusWindow,
                                DWORD BehaviorFlags, D3DPRESENT_PARAMETERS* pPresentationParameters,
                                D3DDISPLAYMODEEX* pFullscreenDisplayMode, IDirect3DDevice9Ex** ppReturnedDeviceInterface)
{
    LogCreateDeviceRequest("CreateDeviceEx", Adapter, DeviceType, hFocusWindow, BehaviorFlags, pPresentationParameters);
    CleanupStaleBridgeIfWindowGone();

    HWND gameHwnd = nullptr;
    UINT width = 0;
    UINT height = 0;
    const char* rejectReason = nullptr;

    EnterCriticalSection(&g_bridgeCs);
    const bool wantBridge =
        (ppReturnedDeviceInterface != nullptr) &&
        ShouldBridge(DeviceType, hFocusWindow, pPresentationParameters, gameHwnd, width, height, rejectReason);
    LeaveCriticalSection(&g_bridgeCs);

    if (!wantBridge)
    {
        LogLine("CreateDeviceEx not bridged (reason=%s)",
                rejectReason != nullptr ? rejectReason : "null_out_device_ptr");
    }
    else
    {
        const D3DPRESENT_PARAMETERS callerCopy = *pPresentationParameters;
        D3DPRESENT_PARAMETERS localPP = *pPresentationParameters;
        const bool wasFullscreen = !callerCopy.Windowed;

        PrepareWindowedPP(localPP, gameHwnd, width, height);

        g_inCreateDevice = true;
        const HRESULT hr = o_CreateDeviceEx(This, Adapter, DeviceType, hFocusWindow, BehaviorFlags, &localPP, nullptr,
                                            ppReturnedDeviceInterface);
        g_inCreateDevice = false;

        if (FAILED(hr) || *ppReturnedDeviceInterface == nullptr)
        {
            LogLine("ERROR: Bridged o_CreateDeviceEx failed (hr=0x%08lX, %ux%u, fmt=%u)", hr, localPP.BackBufferWidth,
                    localPP.BackBufferHeight, static_cast<unsigned>(localPP.BackBufferFormat));
        }
        else
        {
            EnterCriticalSection(&g_bridgeCs);
            const bool ok = SetupBridgeForNewDevice(*ppReturnedDeviceInterface, gameHwnd, localPP.BackBufferWidth,
                                                    localPP.BackBufferHeight, callerCopy.PresentationInterval, true,
                                                    wasFullscreen);
            if (ok)
                StartDepth(g_bridge, *ppReturnedDeviceInterface, localPP); // NODIX r137
            LeaveCriticalSection(&g_bridgeCs);

            if (ok)
            {
                *pPresentationParameters = localPP;
                pPresentationParameters->Windowed = callerCopy.Windowed;
                pPresentationParameters->hDeviceWindow = callerCopy.hDeviceWindow;
                LogLine("CreateDeviceEx bridged (%ux%u, fullscreen=%d)", localPP.BackBufferWidth,
                        localPP.BackBufferHeight, wasFullscreen ? 1 : 0);
                return hr;
            }

            LogLine("ERROR: SetupBridgeForNewDevice failed; falling back to unbridged CreateDeviceEx");
            (*ppReturnedDeviceInterface)->Release();
            *ppReturnedDeviceInterface = nullptr;
        }
    }

    g_inCreateDevice = true;
    const HRESULT fallbackHr = o_CreateDeviceEx(This, Adapter, DeviceType, hFocusWindow, BehaviorFlags,
                                                pPresentationParameters, pFullscreenDisplayMode,
                                                ppReturnedDeviceInterface);
    g_inCreateDevice = false;
    LogLine("CreateDeviceEx fallback returned hr=0x%08lX", fallbackHr);
    return fallbackHr;
}
} // namespace

// NODIX r137: with_dx12/dx9_depth.cpp's LOG_* lines (depth_shim/pch.h).
void NodixDepthLog(const std::string& text) { LogLine("%s", text.c_str()); }

extern "C"
{
IDirect3D9* WINAPI Proxy_Direct3DCreate9(UINT SDKVersion)
{
    LogLine("Direct3DCreate9(SDKVersion=%u)", SDKVersion);
    if (!EnsureRealD3D9() || g_real.Direct3DCreate9 == nullptr)
        return nullptr;

    IDirect3D9* obj = g_real.Direct3DCreate9(SDKVersion);
    if (obj != nullptr)
        PatchVtableSlot(obj, 16, reinterpret_cast<void*>(&hkCreateDevice), reinterpret_cast<void**>(&o_CreateDevice));
    return obj;
}

HRESULT WINAPI Proxy_Direct3DCreate9Ex(UINT SDKVersion, IDirect3D9Ex** ppD3D)
{
    LogLine("Direct3DCreate9Ex(SDKVersion=%u)", SDKVersion);
    if (!EnsureRealD3D9() || g_real.Direct3DCreate9Ex == nullptr)
        return D3DERR_NOTAVAILABLE;

    const HRESULT hr = g_real.Direct3DCreate9Ex(SDKVersion, ppD3D);
    if (SUCCEEDED(hr) && ppD3D != nullptr && *ppD3D != nullptr)
    {
        PatchVtableSlot(*ppD3D, 16, reinterpret_cast<void*>(&hkCreateDevice), reinterpret_cast<void**>(&o_CreateDevice));
        PatchVtableSlot(*ppD3D, 20, reinterpret_cast<void*>(&hkCreateDeviceEx),
                        reinterpret_cast<void**>(&o_CreateDeviceEx));
    }
    return hr;
}

IDirect3D9* WINAPI Proxy_Direct3DCreate9On12(UINT SDKVersion, void* pOverrideList, UINT NumOverrideEntries)
{
    if (!EnsureRealD3D9() || g_real.Direct3DCreate9On12 == nullptr)
        return nullptr;
    return g_real.Direct3DCreate9On12(SDKVersion, pOverrideList, NumOverrideEntries);
}

HRESULT WINAPI Proxy_Direct3DCreate9On12Ex(UINT SDKVersion, void* pOverrideList, UINT NumOverrideEntries,
                                           IDirect3D9Ex** ppD3D)
{
    if (!EnsureRealD3D9() || g_real.Direct3DCreate9On12Ex == nullptr)
        return E_NOTIMPL;
    return g_real.Direct3DCreate9On12Ex(SDKVersion, pOverrideList, NumOverrideEntries, ppD3D);
}

int WINAPI Proxy_D3DPERF_BeginEvent(D3DCOLOR col, LPCWSTR wszName)
{
    return (EnsureRealD3D9() && g_real.D3DPERF_BeginEvent != nullptr) ? g_real.D3DPERF_BeginEvent(col, wszName) : 0;
}

int WINAPI Proxy_D3DPERF_EndEvent(void)
{
    return (EnsureRealD3D9() && g_real.D3DPERF_EndEvent != nullptr) ? g_real.D3DPERF_EndEvent() : 0;
}

DWORD WINAPI Proxy_D3DPERF_GetStatus(void)
{
    return (EnsureRealD3D9() && g_real.D3DPERF_GetStatus != nullptr) ? g_real.D3DPERF_GetStatus() : 0;
}

BOOL WINAPI Proxy_D3DPERF_QueryRepeatFrame(void)
{
    return (EnsureRealD3D9() && g_real.D3DPERF_QueryRepeatFrame != nullptr) ? g_real.D3DPERF_QueryRepeatFrame()
                                                                            : FALSE;
}

void WINAPI Proxy_D3DPERF_SetMarker(D3DCOLOR col, LPCWSTR wszName)
{
    if (EnsureRealD3D9() && g_real.D3DPERF_SetMarker != nullptr)
        g_real.D3DPERF_SetMarker(col, wszName);
}

void WINAPI Proxy_D3DPERF_SetOptions(DWORD dwOptions)
{
    if (EnsureRealD3D9() && g_real.D3DPERF_SetOptions != nullptr)
        g_real.D3DPERF_SetOptions(dwOptions);
}

void WINAPI Proxy_D3DPERF_SetRegion(D3DCOLOR col, LPCWSTR wszName)
{
    if (EnsureRealD3D9() && g_real.D3DPERF_SetRegion != nullptr)
        g_real.D3DPERF_SetRegion(col, wszName);
}

int WINAPI Proxy_DebugSetLevel(int level)
{
    return (EnsureRealD3D9() && g_real.DebugSetLevel != nullptr) ? g_real.DebugSetLevel(level) : 0;
}

void WINAPI Proxy_DebugSetMute(void)
{
    if (EnsureRealD3D9() && g_real.DebugSetMute != nullptr)
        g_real.DebugSetMute();
}

void* WINAPI Proxy_Direct3DShaderValidatorCreate9(void)
{
    return (EnsureRealD3D9() && g_real.Direct3DShaderValidatorCreate9 != nullptr)
               ? g_real.Direct3DShaderValidatorCreate9()
               : nullptr;
}

void WINAPI Proxy_PSGPError(void* pProcessVertices, int error, unsigned count)
{
    if (EnsureRealD3D9() && g_real.PSGPError != nullptr)
        g_real.PSGPError(pProcessVertices, error, count);
}

void WINAPI Proxy_PSGPSampleTexture(void* pProcessVertices, unsigned coordSet, float (*pCoord)[4], unsigned count,
                                    float (*pResult)[4])
{
    if (EnsureRealD3D9() && g_real.PSGPSampleTexture != nullptr)
        g_real.PSGPSampleTexture(pProcessVertices, coordSet, pCoord, count, pResult);
}
}

namespace
{
LPTOP_LEVEL_EXCEPTION_FILTER g_prevExceptionFilter = nullptr;
PVOID g_vehHandle = nullptr;
volatile LONG g_vehLogs = 0;

bool IsFatalHardwareException(DWORD code)
{
    switch (code)
    {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_IN_PAGE_ERROR:
    case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_PRIV_INSTRUCTION:
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_STACK_OVERFLOW:
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
        return true;
    default:
        return false;
    }
}

void LogExceptionDetails(const char* prefix, EXCEPTION_POINTERS* ep)
{
    if (ep == nullptr || ep->ExceptionRecord == nullptr)
        return;

    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    void* addr = ep->ExceptionRecord->ExceptionAddress;
    wchar_t modBuf[128] = {};
    FormatAddressModule(addr, modBuf, _countof(modBuf));

    char avInfo[96] = {};
    if ((code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR) &&
        ep->ExceptionRecord->NumberParameters >= 2)
    {
        const ULONG_PTR op = ep->ExceptionRecord->ExceptionInformation[0];
        const ULONG_PTR target = ep->ExceptionRecord->ExceptionInformation[1];
        const char* opStr = (op == 0) ? "read" : (op == 1) ? "write" : (op == 8) ? "dep" : "access";
        _snprintf_s(avInfo, sizeof(avInfo), _TRUNCATE, " [%s 0x%p]", opStr, reinterpret_cast<void*>(target));
    }

#ifdef _M_IX86
    const DWORD eip = (ep->ContextRecord != nullptr) ? ep->ContextRecord->Eip : 0;
    const DWORD esp = (ep->ContextRecord != nullptr) ? ep->ContextRecord->Esp : 0;
    const DWORD ebp = (ep->ContextRecord != nullptr) ? ep->ContextRecord->Ebp : 0;
    LogLine("%s: code=0x%08lX, addr=0x%p [%ls]%s, flags=0x%08lX, tid=%lu, EIP=0x%08lX ESP=0x%08lX EBP=0x%08lX",
            prefix, code, addr, modBuf, avInfo, ep->ExceptionRecord->ExceptionFlags, GetCurrentThreadId(), eip, esp,
            ebp);
#else
    LogLine("%s: code=0x%08lX, addr=0x%p [%ls]%s, flags=0x%08lX, tid=%lu", prefix, code, addr, modBuf, avInfo,
            ep->ExceptionRecord->ExceptionFlags, GetCurrentThreadId());
#endif
}

LONG WINAPI NodixVehFilter(EXCEPTION_POINTERS* ep)
{
    if (ep != nullptr && ep->ExceptionRecord != nullptr && IsFatalHardwareException(ep->ExceptionRecord->ExceptionCode))
    {
        if (InterlockedIncrement(&g_vehLogs) <= 8)
            LogExceptionDetails("FIRST-CHANCE EXCEPTION (VEH)", ep);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

LONG WINAPI NodixCrashFilter(EXCEPTION_POINTERS* ep)
{
    LogExceptionDetails("FATAL UNHANDLED EXCEPTION", ep);

    if (g_prevExceptionFilter != nullptr && g_prevExceptionFilter != &NodixCrashFilter)
        return g_prevExceptionFilter(ep);
    return EXCEPTION_CONTINUE_SEARCH;
}
} // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID /*lpReserved*/)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        g_selfModule = hModule;
        DisableThreadLibraryCalls(hModule);
        InitializeCriticalSection(&g_logCs);
        g_logCsInited = true;
        InitializeCriticalSection(&g_bridgeCs);
        g_bridgeCsInited = true;
        InitPaths(hModule);
        g_vehHandle = AddVectoredExceptionHandler(1, NodixVehFilter);
        g_prevExceptionFilter = SetUnhandledExceptionFilter(NodixCrashFilter);
        LogLine("d3d9_x86 attached in %ls (pid=%lu)", g_gameExeName.c_str(),
                static_cast<unsigned long>(GetCurrentProcessId()));
    }
    else if (reason == DLL_PROCESS_DETACH)
    {
        SetUnhandledExceptionFilter(g_prevExceptionFilter);
        if (g_vehHandle != nullptr)
        {
            RemoveVectoredExceptionHandler(g_vehHandle);
            g_vehHandle = nullptr;
        }
        if (g_bridgeCsInited)
        {
            EnterCriticalSection(&g_bridgeCs);
            if (g_bridge != nullptr && g_bridge->ctrl != nullptr)
            {
                InterlockedExchange(&g_bridge->ctrl->shutdownRequested, 1);
                InterlockedExchange(&g_bridge->ctrl->hostReady, 0);
                if (g_bridge->hEvt != nullptr)
                    SetEvent(g_bridge->hEvt);
            }
            LeaveCriticalSection(&g_bridgeCs);
        }
        LogLine("d3d9_x86 detaching");
        if (g_logFile != INVALID_HANDLE_VALUE)
        {
            CloseHandle(g_logFile);
            g_logFile = INVALID_HANDLE_VALUE;
        }
    }
    return TRUE;
}
