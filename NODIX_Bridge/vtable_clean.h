#pragma once

// NODIX r139b: the function a system DLL's own vtable holds for a slot, as written in the DLL's file on disk (rebased to
// where the DLL is loaded) - the address no overlay's vtable patch has changed.
//
// Why: our proxies patch vtable slots, and so do overlays (Steam's gameoverlayrenderer, Epic's EOSOVH). When two or
// more of them re-patch a slot behind each other, each one's "original" can end up being another hook, and the calls
// go round for ever (Tomb Raider 2013: stack overflow on Release, then on Present). A hook that sees itself entered again
// on the same thread ends the loop by calling this address once: d3d9 / dxgi do the work exactly one time, as the game
// asked, and every hook on the way back up returns normally.
//
// CRT-free (only kernel32): safe from any hook, at any time after the DLL is loaded.

#include <windows.h>
#include <cstddef>
#include <cstdint>

inline bool NodixReadFileAt(HANDLE f, DWORD offset, void* dst, DWORD size)
{
    LARGE_INTEGER li {};
    li.QuadPart = offset;
    DWORD got = 0;
    return SetFilePointerEx(f, li, nullptr, FILE_BEGIN) && ReadFile(f, dst, size, &got, nullptr) && got == size;
}

// expectedName: the system DLL the vtable must live in (L"d3d9.dll", L"dxgi.dll"); notModule: our own proxy (a proxy
// named like the system DLL must never be taken for it). nullptr when the slot cannot be read back safely.
inline void* NodixCleanVtableEntry(const void* obj, size_t index, const wchar_t* expectedName, HMODULE notModule)
{
    if (obj == nullptr)
        return nullptr;
    void* const* vtable = *reinterpret_cast<void* const* const*>(obj);
    if (vtable == nullptr)
        return nullptr;
    const void* slot = &vtable[index];

    // The vtable itself must be inside the system DLL's image (an overlay that swapped the whole vtable pointer for a
    // copy of its own is not read).
    HMODULE mod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(slot), &mod) ||
        mod == nullptr || mod == notModule)
        return nullptr;

    wchar_t path[MAX_PATH] = {};
    const DWORD pathLen = GetModuleFileNameW(mod, path, MAX_PATH);
    if (pathLen == 0 || pathLen >= MAX_PATH)
        return nullptr;
    const wchar_t* base = path;
    for (const wchar_t* p = path; *p != 0; ++p)
        if (*p == L'\\' || *p == L'/')
            base = p + 1;
    if (expectedName != nullptr && lstrcmpiW(base, expectedName) != 0)
        return nullptr;

    const uintptr_t loadBase = reinterpret_cast<uintptr_t>(mod);
    const auto* dosMem = reinterpret_cast<const IMAGE_DOS_HEADER*>(mod);
    const auto* ntMem = reinterpret_cast<const IMAGE_NT_HEADERS*>(loadBase + dosMem->e_lfanew);
    const uintptr_t imageSize = ntMem->OptionalHeader.SizeOfImage;
    const uint32_t rva = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(slot) - loadBase);

    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return nullptr;

    uintptr_t onDisk = 0;
    uintptr_t diskImageBase = 0;
    bool found = false;
    IMAGE_DOS_HEADER dos {};
    IMAGE_NT_HEADERS nt {};
    if (NodixReadFileAt(f, 0, &dos, sizeof(dos)) && dos.e_magic == IMAGE_DOS_SIGNATURE &&
        NodixReadFileAt(f, static_cast<DWORD>(dos.e_lfanew), &nt, sizeof(nt)) && nt.Signature == IMAGE_NT_SIGNATURE &&
        nt.FileHeader.Machine == ntMem->FileHeader.Machine)
    {
        diskImageBase = static_cast<uintptr_t>(nt.OptionalHeader.ImageBase);
        const DWORD secOffset = static_cast<DWORD>(dos.e_lfanew) + offsetof(IMAGE_NT_HEADERS, OptionalHeader) +
                                nt.FileHeader.SizeOfOptionalHeader;
        for (WORD i = 0; i < nt.FileHeader.NumberOfSections && !found; ++i)
        {
            IMAGE_SECTION_HEADER sec {};
            if (!NodixReadFileAt(f, secOffset + i * static_cast<DWORD>(sizeof(sec)), &sec, sizeof(sec)))
                break;
            if (rva >= sec.VirtualAddress && rva + sizeof(uintptr_t) <= sec.VirtualAddress + sec.SizeOfRawData)
                found = NodixReadFileAt(f, sec.PointerToRawData + (rva - sec.VirtualAddress), &onDisk,
                                        static_cast<DWORD>(sizeof(onDisk)));
        }
    }
    CloseHandle(f);
    if (!found || onDisk < diskImageBase)
        return nullptr;

    // The file holds the address for the DLL's preferred base; the loader moved it by (loadBase - preferred).
    const uintptr_t fn = onDisk - diskImageBase + loadBase;
    if (fn < loadBase || fn >= loadBase + imageSize)
        return nullptr;

    // ...and it must be code
    MEMORY_BASIC_INFORMATION mbi {};
    if (VirtualQuery(reinterpret_cast<const void*>(fn), &mbi, sizeof(mbi)) == 0 ||
        (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) == 0)
        return nullptr;
    return reinterpret_cast<void*>(fn);
}

// Counts how deep one hook is entered on this thread for one object. Entered again for the same object while it is
// still running there = a loop between hooks (no d3d9 / dxgi call goes back through its own vtable entry).
struct NodixReentry
{
    struct State
    {
        const void* obj = nullptr;
        int depth = 0;
    };
    NodixReentry(State& s, const void* obj) : state(s), prevObj(s.obj), prevDepth(s.depth)
    {
        depth = (s.depth > 0 && s.obj == obj) ? s.depth + 1 : 1;
        s.obj = obj;
        s.depth = depth;
    }
    ~NodixReentry()
    {
        state.obj = prevObj;
        state.depth = prevDepth;
    }
    NodixReentry(const NodixReentry&) = delete;
    NodixReentry& operator=(const NodixReentry&) = delete;

    State& state;
    const void* prevObj;
    int prevDepth;
    int depth = 1;
};
