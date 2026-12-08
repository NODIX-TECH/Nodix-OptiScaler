#include "pch.h"
#include "dllmain.h"

#include "Util.h"
#include "Config.h"
#include "Logger.h"
#include "resource.h"
#include "DllNames.h"
#include "BuildInfo.h"
#include "misc/GameConfigs.h"
#include "plugins/PluginApi.h"
#include <menu/menu_overlay_base.h>

#include "proxies/Dxgi_Proxy.h"
#include "proxies/Kernel32_Proxy.h"
#include "proxies/KernelBase_Proxy.h"
#include "proxies/Ntdll_Proxy.h"
#include <proxies/IGDExt_Proxy.h>

#include <proxies/XeSS_Proxy.h>
#include <proxies/XeFG_Proxy.h>
#include <proxies/XeLL_Proxy.h>
#include <proxies/Nvngx_Proxy.h>
#include <proxies/FfxApi_Proxy.h>

#include "inputs/FSR2_Dx11.h"
#include "inputs/FSR2_Dx12.h"
#include "inputs/FSR2_Vk.h"
#include "inputs/FSR3_Dx12.h"
#include "inputs/FG/FSR3_Dx12_FG.h"
#include "inputs/FG/XeFG_Inputs_Dx12.h"

#include <hooks/Amdxc64_Hooks.h>
#include <hooks/Dxgi_Hooks.h>
#include <hooks/D3D9_Hooks.h>
#include <hooks/D3D11_Hooks.h>
#include <hooks/D3D12_Hooks.h>
#include <hooks/Vulkan_Hooks.h>
#include <hooks/Ntdll_Hooks.h>
#include <hooks/Kernel_Hooks.h>
#include <hooks/Gdi32_Hooks.h>
#include <hooks/Wintrust_Hooks.h>
#include <hooks/Crypt32_Hooks.h>
#include <hooks/Advapi32_Hooks.h>
#include <hooks/Streamline_Hooks.h>

#include <nvapi/NvApiHooks.h>

#include "spoofing/User32_Spoofing.h"

#include <cwctype>
#include <magic_enum.hpp>
#include <version_check.h>
#include <misc/IdentifyGpu.h>
#include <misc/CrashDumps.h>
#include <sha1/sha1.hpp>

static std::vector<HMODULE> _asiHandles;
static std::vector<std::filesystem::directory_entry> _lateLoadingEntries;
static bool _passThruMode = false;
static bool _staticLoad = false;

typedef const char*(CDECL* PFN_wine_get_version)(void);
typedef void (*PFN_InitializeASI)(void);
typedef bool (*PFN_PatchResult)(void);

static inline void* ManualGetProcAddress(HMODULE hModule, const char* functionName)
{
    if (!hModule)
        return nullptr;

    // Verify the alignment
    auto dosHeader = (IMAGE_DOS_HEADER*) hModule;
    if (dosHeader->e_magic != IMAGE_DOS_SIGNATURE)
        return nullptr;

    auto ntHeaders = (IMAGE_NT_HEADERS*) ((BYTE*) hModule + dosHeader->e_lfanew);
    if (ntHeaders->Signature != IMAGE_NT_SIGNATURE)
        return nullptr;

    // Look at the export directory
    IMAGE_DATA_DIRECTORY exportData = ntHeaders->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!exportData.VirtualAddress)
        return nullptr;

    auto exportDir = (IMAGE_EXPORT_DIRECTORY*) ((BYTE*) hModule + exportData.VirtualAddress);

    DWORD* nameRvas = (DWORD*) ((BYTE*) hModule + exportDir->AddressOfNames);
    WORD* ordinalTable = (WORD*) ((BYTE*) hModule + exportDir->AddressOfNameOrdinals);
    DWORD* functionTable = (DWORD*) ((BYTE*) hModule + exportDir->AddressOfFunctions);

    // Iterate over exported names
    for (DWORD i = 0; i < exportDir->NumberOfNames; ++i)
    {
        const char* name = (const char*) hModule + nameRvas[i];
        if (_stricmp(name, functionName) == 0)
        {
            WORD ordinal = ordinalTable[i];
            DWORD funcRva = functionTable[ordinal];
            return (BYTE*) hModule + funcRva;
        }
    }

    return nullptr; // Not found
}

static bool IsRunningOnWine()
{
    LOG_FUNC();

    HMODULE ntdll = GetModuleHandle(L"ntdll.dll");

    if (!ntdll)
    {
        LOG_WARN("Not running on NT!?!");
        return true;
    }

    auto pWineGetVersion = (PFN_wine_get_version) KernelBaseProxy::GetProcAddress_()(ntdll, "wine_get_version");

    // Workaround for the ntdll-Hide_Wine_Exports patch
    if (!pWineGetVersion && KernelBaseProxy::GetProcAddress_()(ntdll, "wine_server_call") != nullptr)
        pWineGetVersion = (PFN_wine_get_version) ManualGetProcAddress(ntdll, "wine_get_version");

    if (pWineGetVersion)
    {
        LOG_INFO("Running on Wine {0}!", pWineGetVersion());
        return true;
    }

    LOG_WARN("Wine not detected");
    return false;
}

uint32_t CheckAgilitySDK(HMODULE exe)
{
    auto version = reinterpret_cast<const uint32_t*>(GetProcAddress(exe, "D3D12SDKVersion"));
    auto path = reinterpret_cast<const char* const*>(GetProcAddress(exe, "D3D12SDKPath"));

    LOG_INFO(" ");

    if (version && path)
    {
        LOG_INFO("Agility SDK Version: {}", *version);
        LOG_INFO("Agility SDK Path: {}", *path);

        return *version;
    }

    LOG_INFO("Agility SDK exports missing");
    return 0;
}

UINT customD3D12SDKVersion = 615;

static void RunAgilityUpgrade(HMODULE dx12Module)
{
    typedef HRESULT (*PFN_IsDeveloperModeEnabled)(BOOL* isEnabled);
    PFN_IsDeveloperModeEnabled o_IsDeveloperModeEnabled =
        (PFN_IsDeveloperModeEnabled) GetProcAddress(GetModuleHandle(L"kernelbase.dll"), "IsDeveloperModeEnabled");

    if (o_IsDeveloperModeEnabled == nullptr)
    {
        LOG_ERROR("Failed to get IsDeveloperModeEnabled function address");
        return;
    }

    auto hk_IsDeveloperModeEnabled = [](BOOL* isEnabled) -> HRESULT
    {
        *isEnabled = TRUE;
        return S_OK;
    };

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(&(PVOID&) o_IsDeveloperModeEnabled, static_cast<HRESULT (*)(BOOL*)>(hk_IsDeveloperModeEnabled));
    auto detourResult = DetourTransactionCommit();

    if (detourResult != NO_ERROR)
    {
        LOG_ERROR("Failed to attach detour: {:X}", detourResult);
        return;
    }

    if (Config::Instance()->FsrAgilitySDKUpgrade.value_or_default())
    {
        Microsoft::WRL::ComPtr<ID3D12SDKConfiguration> sdkConfig;
        auto hr = D3D12GetInterface(CLSID_D3D12SDKConfiguration, IID_PPV_ARGS(&sdkConfig));

        if (SUCCEEDED(hr))
        {
            static bool pathSet = false;
            static std::string path; // narrow string

            if (!pathSet)
            {
                std::error_code ec;
                std::wstring widePath = std::filesystem::relative(Config::Instance()->MainDllPath.value(),
                                                                  Util::ExePath().parent_path(), ec);

                // SDK path must be relative to the exe, not possible across drives
                if (!widePath.empty())
                {
                    widePath = widePath + L"\\D3D12_OptiScaler\\";

                    // Properly convert wstring → string
                    int size = WideCharToMultiByte(CP_UTF8, 0, widePath.c_str(), -1, nullptr, 0, nullptr, nullptr);
                    path.resize(size - 1);
                    WideCharToMultiByte(CP_UTF8, 0, widePath.c_str(), -1, path.data(), size, nullptr, nullptr);
                }

                pathSet = true;
            }

            if (path.empty())
            {
                LOG_ERROR("Can't upgrade Agility SDK, Opti folder isn't reachable from the exe folder");
            }
            else
            {
                hr = sdkConfig->SetSDKVersion(customD3D12SDKVersion, reinterpret_cast<LPCSTR>(path.c_str()));
                if (FAILED(hr))
                {
                    LOG_ERROR("Failed to upgrade Agility SDK: {0}", hr);
                }
                else
                {
                    LOG_INFO("Agility SDK upgraded successfully");
                }
            }
        }
        else
        {
            LOG_ERROR("Failed to get D3D12 SDK Configuration interface: {0}", hr);
        }
    }

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourDetach(&(PVOID&) o_IsDeveloperModeEnabled, static_cast<HRESULT (*)(BOOL*)>(hk_IsDeveloperModeEnabled));
    detourResult = DetourTransactionCommit();

    if (detourResult != NO_ERROR)
    {
        LOG_ERROR("Failed to detach detour: {:X}", detourResult);
        return;
    }
}

// Remembers the plugin for the menu
static void RegisterLoadedAsi(const std::filesystem::path& path)
{
    std::string name = wstring_to_string(path.filename().wstring()); // .string() can crash
    std::string version = Util::GetFileVersionString(path.wstring());
    auto& state = State::Instance();
    std::lock_guard<std::mutex> lock(state.loadedAsiPluginsMutex);
    // Late-load entries can be handled more than once
    for (const auto& plugin : state.loadedAsiPlugins)
    {
        if (plugin.name == name)
            return;
    }
    state.loadedAsiPlugins.push_back({ name, version });
}

static bool WantsXeFGUnlocker()
{
    const auto& state = State::Instance();
    const auto cfg = Config::Instance();
    if (state.nodixXefg || state.activeFgOutput == FGOutput::XeFG)
        return true;
    if (state.activeFgOutput == FGOutput::SuperMotion && cfg->SM_Engine.value_or_default() == 5 &&
        !cfg->SM_XessTensor.value_or_default())
        return true;
    return false;
}

BOOL WINAPI _OptiScaler_IsMenuVisible() { return MenuOverlayBase::IsVisible() ? TRUE : FALSE; }
void WINAPI _OptiScaler_ToggleMenu() { MenuOverlayBase::ToggleVisible(); }
int WINAPI _OptiScaler_GetShortcutKey() { return Config::Instance()->ShortcutKey.value_or_default(); }
// NODIX r137: a 32-bit DX9 game's depth, uploaded by NODIX_Host64 (D3D12, R16_FLOAT, near 1), for this frame's Present.
void SuperMotionSetBridgeDepth(ID3D12Resource* depth, UINT width, UINT height, bool inverted);
void WINAPI _OptiScaler_SetBridgeDepth(ID3D12Resource* depth, UINT width, UINT height, BOOL inverted)
{
    SuperMotionSetBridgeDepth(depth, width, height, inverted != FALSE);
}
// NODIX r138j: the same game's frame at its own size (the host enlarges it over the window), for this frame's Present:
// DLSS 5 works on these pixels. The texture stays untouched until two Presents later and is left in COMMON.
void SuperMotionSetBridgeColor(ID3D12Resource* color, UINT width, UINT height);
void WINAPI _OptiScaler_SetBridgeColor(ID3D12Resource* color, UINT width, UINT height)
{
    SuperMotionSetBridgeColor(color, width, height);
}

void LoadAsiPlugins()
{
    std::filesystem::path pluginPath(Config::Instance()->PluginPath.value_or(L"plugins"));
    auto folderPath = pluginPath.wstring();

    LOG_DEBUG(L"Checking {} for *.asi", folderPath);

    if (!std::filesystem::exists(pluginPath))
        return;

    for (const auto& entry : std::filesystem::directory_iterator(folderPath))
    {
        if (!entry.is_regular_file())
            continue;

        std::wstring ext = entry.path().extension().wstring();
        std::transform(ext.begin(), ext.end(), ext.begin(), [](wchar_t c) { return std::towlower(c); });

        if (ext == L".asi")
        {
            std::wstring fileName = entry.path().filename().wstring();
            std::transform(fileName.begin(), fileName.end(), fileName.begin(),
                           [](wchar_t c) { return std::towlower(c); });

            if (fileName.find(L"xefgunlock") != std::wstring::npos && !WantsXeFGUnlocker())
            {
                LOG_INFO(L"NODIX: Skipping {} (XeFG unlocker not needed for active FG mode)", entry.path().wstring());
                continue;
            }

            if (fileName.rfind(L"-loadlate") != std::wstring::npos)
            {
                _lateLoadingEntries.push_back(entry);
                continue;
            }

            if (KernelBaseProxy::GetModuleHandleW_()(entry.path().filename().c_str()) != nullptr)
            {
                LOG_DEBUG(L"ASI plugin already loaded, skipping: {}", entry.path().wstring());
                continue;
            }

            HMODULE hMod = NtdllProxy::LoadLibraryExW_Ldr(entry.path().c_str(), NULL, 0);

            if (hMod != nullptr)
            {
                LOG_INFO(L"Loaded: {}", entry.path().wstring());
                _asiHandles.push_back(hMod);

                auto init = (PFN_InitializeASI) KernelBaseProxy::GetProcAddress_()(hMod, "InitializeASI");
                auto patchResult = (PFN_PatchResult) KernelBaseProxy::GetProcAddress_()(hMod, "PatchResult");

                RegisterLoadedAsi(entry.path());

                if (init != nullptr)
                    init();

                PluginApi::InitPlugin(
                    hMod, (PFN_OptiPluginInit) KernelBaseProxy::GetProcAddress_()(hMod, OPTI_PLUGIN_INIT_NAME),
                    entry.path());

                if (patchResult != nullptr)
                {
                    auto pr = patchResult();

                    if (pr)
                    {
                        LOG_INFO("Game patching is successful");
                        State::Instance().isOptiPatcherSucceed = true;

                        LOG_INFO("Disabling spoofing");

                        if (!Config::Instance()->DxgiSpoofing.has_value())
                            Config::Instance()->DxgiSpoofing.set_volatile_value(false);

                        if (!Config::Instance()->VulkanSpoofing.has_value() ||
                            !Config::Instance()->VulkanSpoofing.value_for_config())
                        {
                            Config::Instance()->VulkanSpoofing.set_volatile_value(false);
                        }

                        if (!Config::Instance()->VulkanExtensionSpoofing.has_value())
                            Config::Instance()->VulkanExtensionSpoofing.set_volatile_value(false);
                    }
                }
            }
            else
            {
                DWORD err = GetLastError();
                LOG_ERROR(L"Failed to load: {}, error {:X}", entry.path().wstring(), err);
            }
        }
    }

    if (_lateLoadingEntries.size() > 0)
    {
        std::thread(
            []()
            {
                try
                {

                    auto delay = Config::Instance()->LateAsiPluginsDelay.value_or_default();
                    LOG_INFO("Waiting {} seconds before loading late-load plugins...", delay);
                    std::this_thread::sleep_for(std::chrono::seconds(delay));

                    for (const auto& entry : _lateLoadingEntries)
                    {
                        std::wstring lateName = entry.path().filename().wstring();
                        std::transform(lateName.begin(), lateName.end(), lateName.begin(),
                                       [](wchar_t c) { return std::towlower(c); });

                        if (lateName.find(L"xefgunlock") != std::wstring::npos && !WantsXeFGUnlocker())
                        {
                            LOG_INFO(L"NODIX: Skipping late {} (XeFG unlocker not needed for active FG mode)",
                                     entry.path().wstring());
                            continue;
                        }

                        if (KernelBaseProxy::GetModuleHandleW_()(entry.path().filename().c_str()) != nullptr)
                        {
                            LOG_DEBUG(L"ASI plugin already loaded, skipping: {}", entry.path().wstring());
                            continue;
                        }

                        HMODULE hMod = NtdllProxy::LoadLibraryExW_Ldr(entry.path().c_str(), NULL, 0);

                        if (hMod != nullptr)
                        {
                            LOG_INFO(L"Loaded late: {}", entry.path().wstring());
                            _asiHandles.push_back(hMod);

                            auto init = (PFN_InitializeASI) KernelBaseProxy::GetProcAddress_()(hMod, "InitializeASI");

                            auto patchResult =
                                (PFN_PatchResult) KernelBaseProxy::GetProcAddress_()(hMod, "PatchResult");

                            RegisterLoadedAsi(entry.path());

                            if (init != nullptr)
                                init();

                            PluginApi::InitPlugin(
                                hMod,
                                (PFN_OptiPluginInit) KernelBaseProxy::GetProcAddress_()(hMod, OPTI_PLUGIN_INIT_NAME),
                                entry.path());

                            if (patchResult != nullptr)
                            {
                                auto pr = patchResult();
                                if (pr)
                                {
                                    LOG_INFO("Game patching is successful");
                                    State::Instance().isOptiPatcherSucceed = true;
                                    LOG_INFO("Disabling spoofing");

                                    if (!Config::Instance()->DxgiSpoofing.has_value())
                                        Config::Instance()->DxgiSpoofing.set_volatile_value(false);

                                    if (!Config::Instance()->VulkanSpoofing.has_value() ||
                                        !Config::Instance()->VulkanSpoofing.value_for_config())
                                    {
                                        Config::Instance()->VulkanSpoofing.set_volatile_value(false);
                                    }

                                    if (!Config::Instance()->VulkanExtensionSpoofing.has_value())
                                        Config::Instance()->VulkanExtensionSpoofing.set_volatile_value(false);
                                }
                            }
                        }
                        else
                        {
                            DWORD err = GetLastError();
                            LOG_ERROR(L"Failed to load: {}, error {:X}", entry.path().wstring(), err);
                        }
                    }
                }
                catch (...)
                {
                    LOG_ERROR("Exception occurred while loading late-load plugins");
                }
            })
            .detach();
    }
}

// With Luma, both are loaded after its D3D12 device creation, Special K loads ReShade too
static bool ShouldLoadSpecialK()
{
    return skModule == nullptr && Config::Instance()->LoadSpecialK.value_or_default() &&
           !Config::Instance()->CreateD3D12DeviceForLuma.value_or_default();
}

static bool ShouldLoadReShade()
{
    return reshadeModule == nullptr && Config::Instance()->LoadReShade.value_or_default() &&
           !Config::Instance()->CreateD3D12DeviceForLuma.value_or_default();
}

static bool ShouldLoadForLuma()
{
    return Config::Instance()->CreateD3D12DeviceForLuma.value_or_default() &&
           ((skModule == nullptr && Config::Instance()->LoadSpecialK.value_or_default()) ||
            (reshadeModule == nullptr && Config::Instance()->LoadReShade.value_or_default()));
}

static void LoadInjectedDlls()
{
    // No RESHADE_DISABLE_GRAPHICS_HOOK, Special K sets it itself when it wants ReShade without hooks
    if (ShouldLoadSpecialK())
    {
        auto skFile = Util::ExePath().parent_path() / L"SpecialK64.dll";

        State::EnableServeOriginal(200);
        skModule = NtdllProxy::LoadLibraryExW_Ldr(skFile.c_str(), NULL, 0);
        State::DisableServeOriginal(200);

        LOG_INFO("Loading SpecialK64.dll, result: {0:X}", (UINT64) skModule);
    }

    // Special K loads ReShade itself
    if (ShouldLoadReShade() && skModule != nullptr)
    {
        LOG_WARN("Special K is loaded, skipping ReShade");
    }
    else if (ShouldLoadReShade())
    {
        auto rsFile = Util::ReShadePath();
        SetEnvironmentVariableW(L"RESHADE_DISABLE_LOADING_CHECK", L"1");

        State::EnableServeOriginal(201);
        reshadeModule = NtdllProxy::LoadLibraryExW_Ldr(rsFile.c_str(), NULL, 0);
        State::DisableServeOriginal(201);

        LOG_INFO("Loading {}, result: {:X}", rsFile.filename().string(), (size_t) reshadeModule);
    }
}

DWORD WINAPI getGpuInfo(LPVOID hModuleVoid);

typedef int(WINAPI* PFN_ExeEntry)(PVOID);
static PFN_ExeEntry o_ExeEntry = nullptr;
static std::atomic<bool> _entryLoadsStarted = false;
static std::atomic<bool> _entryLoadsDone = false;

// Not call_once, an asi creating a factory while loading would call this again
static void RunEntryLoads()
{
    if (_entryLoadsStarted.exchange(true))
        return;

    // hkExeEntry waits for it, also when a load throws on another thread
    struct DoneGuard
    {
        ~DoneGuard()
        {
            _entryLoadsDone = true;
            _entryLoadsDone.notify_all();
        }
    } doneGuard;

    LOG_INFO("Loading injected dlls");

    // Special K and ReShade should hook before us, ReShade above our FG swapchain uses freed objects
    if ((skModule != nullptr || !Config::Instance()->LoadSpecialK.value_or_default()) &&
        !Config::Instance()->LoadReShade.value_or_default())
        DxgiHooks::HookFactoryMethods();

    // Detection fails under the loader lock, nvapi loaded by an injected dll's DllMain would pick fakenvapi
    IdentifyGpu::getAllGpus();

    DxgiHooks::LoadForLuma();
    LoadInjectedDlls();

    // Started here to not create a factory together with the one above
    CreateThread(nullptr, 0, getGpuInfo, GetDllNameWModule(&dx12NamesW), 0, nullptr);
}

static int WINAPI hkExeEntry(PVOID param)
{
    // Restores the entry for anything checking the exe code
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourDetach(&(PVOID&) o_ExeEntry, hkExeEntry);
    DetourTransactionCommit();

    RunEntryLoads();

    // Another thread's factory creation can run the loads, game code shouldn't start before they finish
    _entryLoadsDone.wait(false);

    return o_ExeEntry(param);
}

// Runs after the loader lock is released and before any game code
static bool HookExeEntry()
{
    if (o_ExeEntry != nullptr)
        return true;

    o_ExeEntry = (PFN_ExeEntry) DetourGetEntryPoint(nullptr);

    if (o_ExeEntry == nullptr)
        return false;

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(&(PVOID&) o_ExeEntry, hkExeEntry);

    if (DetourTransactionCommit() != NO_ERROR)
    {
        LOG_ERROR("Can't hook the exe entry, loading now");
        o_ExeEntry = nullptr;
        return false;
    }

    DxgiHooks::PendingLoads = RunEntryLoads;
    return true;
}

static void CheckWorkingMode()
{
    if (!_passThruMode)
        LOG_FUNC();

    bool modeFound = false;
    std::string filename = wstring_to_string(Util::DllPath().filename().wstring()); // .string() can crash
    std::string lCaseFilename(filename);
    std::filesystem::path pluginPath(Config::Instance()->PluginPath.value_or(L"plugins"));
    auto optiDllPath = std::filesystem::path(Config::Instance()->MainDllPath.value());

    for (size_t i = 0; i < lCaseFilename.size(); i++)
        lCaseFilename[i] = std::tolower(lCaseFilename[i]);

    do
    {
        if (!_passThruMode && Config::Instance()->EarlyHooking.value_or_default())
        {
            NtdllHooks::Hook();
            KernelHooks::Hook();
            KernelHooks::HookBase();
        }

        // version.dll
        if (lCaseFilename == "version.dll")
        {
            do
            {
                auto pluginFilePath = pluginPath / L"version.dll";
                originalModule = NtdllProxy::LoadLibraryExW_Ldr(pluginFilePath.wstring().c_str(), NULL, 0);

                if (originalModule != nullptr)
                {
                    if (!_passThruMode)
                        LOG_INFO("OptiScaler working as version.dll, original dll loaded from plugin folder");

                    break;
                }

                originalModule = NtdllProxy::LoadLibraryExW_Ldr(L"version-original.dll", NULL, 0);

                if (originalModule != nullptr)
                {
                    if (!_passThruMode)
                        LOG_INFO("OptiScaler working as version.dll, version-original.dll loaded");

                    break;
                }

                originalModule = NtdllProxy::LoadLibraryExW_Ldr(L"version.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);

                if (originalModule != nullptr && !_passThruMode)
                    LOG_INFO("OptiScaler working as version.dll, system dll loaded");

            } while (false);

            if (originalModule != nullptr)
            {
                dllNames.push_back("version.dll");
                dllNames.push_back("version");
                dllNamesW.push_back(L"version.dll");
                dllNamesW.push_back(L"version");

                shared.LoadOriginalLibrary(originalModule);
                version.LoadOriginalLibrary(originalModule);

                modeFound = true;
            }
            else
            {
                if (!_passThruMode)
                    LOG_ERROR("OptiScaler can't find original version.dll!");
            }

            break;
        }

        // winmm.dll
        if (lCaseFilename == "winmm.dll")
        {
            do
            {
                auto pluginFilePath = pluginPath / L"winmm.dll";
                originalModule = NtdllProxy::LoadLibraryExW_Ldr(pluginFilePath.wstring().c_str(), NULL, 0);

                if (originalModule != nullptr)
                {
                    if (!_passThruMode)
                        LOG_INFO("OptiScaler working as winmm.dll, original dll loaded from plugin folder");

                    break;
                }

                originalModule = NtdllProxy::LoadLibraryExW_Ldr(L"winmm-original.dll", NULL, 0);

                if (originalModule != nullptr)
                {
                    if (!_passThruMode)
                        LOG_INFO("OptiScaler working as winmm.dll, winmm-original.dll loaded");

                    break;
                }

                originalModule = NtdllProxy::LoadLibraryExW_Ldr(L"winmm.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);

                if (originalModule != nullptr && !_passThruMode)
                    LOG_INFO("OptiScaler working as winmm.dll, system dll loaded");

            } while (false);

            if (originalModule != nullptr)
            {
                dllNames.push_back("winmm.dll");
                dllNames.push_back("winmm");
                dllNamesW.push_back(L"winmm.dll");
                dllNamesW.push_back(L"winmm");

                shared.LoadOriginalLibrary(originalModule);
                winmm.LoadOriginalLibrary(originalModule);
                modeFound = true;
            }
            else
            {
                if (!_passThruMode)
                    LOG_ERROR("OptiScaler can't find original winmm.dll!");
            }

            break;
        }

        // wininet.dll
        if (lCaseFilename == "wininet.dll")
        {
            do
            {
                auto pluginFilePath = pluginPath / L"wininet.dll";
                originalModule = NtdllProxy::LoadLibraryExW_Ldr(pluginFilePath.wstring().c_str(), NULL, 0);

                if (originalModule != nullptr)
                {
                    if (!_passThruMode)
                        LOG_INFO("OptiScaler working as wininet.dll, original dll loaded from plugin folder");

                    break;
                }

                originalModule = NtdllProxy::LoadLibraryExW_Ldr(L"wininet-original.dll", NULL, 0);

                if (originalModule != nullptr)
                {
                    if (!_passThruMode)
                        LOG_INFO("OptiScaler working as wininet.dll, wininet-original.dll loaded");

                    break;
                }

                originalModule = NtdllProxy::LoadLibraryExW_Ldr(L"wininet.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);

                if (originalModule != nullptr && !_passThruMode)
                    LOG_INFO("OptiScaler working as wininet.dll, system dll loaded");

            } while (false);

            if (originalModule != nullptr)
            {
                dllNames.push_back("wininet.dll");
                dllNames.push_back("wininet");
                dllNamesW.push_back(L"wininet.dll");
                dllNamesW.push_back(L"wininet");

                shared.LoadOriginalLibrary(originalModule);
                wininet.LoadOriginalLibrary(originalModule);
                modeFound = true;
            }
            else
            {
                if (!_passThruMode)
                    LOG_ERROR("OptiScaler can't find original wininet.dll!");
            }

            break;
        }

        // dbghelp.dll
        if (lCaseFilename == "dbghelp.dll")
        {
            do
            {
                auto pluginFilePath = pluginPath / L"dbghelp.dll";
                originalModule = NtdllProxy::LoadLibraryExW_Ldr(pluginFilePath.wstring().c_str(), NULL, 0);

                if (originalModule != nullptr)
                {
                    if (!_passThruMode)
                        LOG_INFO("OptiScaler working as dbghelp.dll, original dll loaded from plugin folder");

                    break;
                }

                originalModule = NtdllProxy::LoadLibraryExW_Ldr(L"dbghelp-original.dll", NULL, 0);

                if (originalModule != nullptr)
                {
                    if (!_passThruMode)
                        LOG_INFO("OptiScaler working as dbghelp.dll, dbghelp-original.dll loaded");

                    break;
                }

                originalModule = NtdllProxy::LoadLibraryExW_Ldr(L"dbghelp.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);

                if (originalModule != nullptr && !_passThruMode)
                    LOG_INFO("OptiScaler working as dbghelp.dll, system dll loaded");

            } while (false);

            if (originalModule != nullptr)
            {
                dllNames.push_back("dbghelp.dll");
                dllNames.push_back("dbghelp");
                dllNamesW.push_back(L"dbghelp.dll");
                dllNamesW.push_back(L"dbghelp");

                shared.LoadOriginalLibrary(originalModule);
                dbghelp.LoadOriginalLibrary(originalModule);
                modeFound = true;
            }
            else
            {
                if (!_passThruMode)
                    LOG_ERROR("OptiScaler can't find original dbghelp.dll!");
            }

            break;
        }

        // optiscaler.dll
        if (lCaseFilename == "optiscaler.dll")
        {
            if (!_passThruMode)
                LOG_INFO("OptiScaler working as OptiScaler.dll");

            // quick hack for testing
            originalModule = dllModule;

            dllNames.push_back("optiscaler.dll");
            dllNames.push_back("optiscaler");
            dllNamesW.push_back(L"optiscaler.dll");
            dllNamesW.push_back(L"optiscaler");

            modeFound = true;
            break;
        }

        // optiscaler.asi
        if (lCaseFilename == "optiscaler.asi")
        {
            if (!_passThruMode)
                LOG_INFO("OptiScaler working as OptiScaler.asi");

            // quick hack for testing
            originalModule = dllModule;

            dllNames.push_back("optiscaler.asi");
            dllNames.push_back("optiscaler");
            dllNamesW.push_back(L"optiscaler.asi");
            dllNamesW.push_back(L"optiscaler");

            modeFound = true;
            break;
        }

        // winhttp.dll
        if (lCaseFilename == "winhttp.dll")
        {
            do
            {
                auto pluginFilePath = pluginPath / L"winhttp.dll";
                originalModule = NtdllProxy::LoadLibraryExW_Ldr(pluginFilePath.wstring().c_str(), NULL, 0);

                if (originalModule != nullptr)
                {
                    if (!_passThruMode)
                        LOG_INFO("OptiScaler working as winhttp.dll, original dll loaded from plugin folder");

                    break;
                }

                originalModule = NtdllProxy::LoadLibraryExW_Ldr(L"winhttp-original.dll", NULL, 0);

                if (originalModule != nullptr)
                {
                    if (!_passThruMode)
                        LOG_INFO("OptiScaler working as winhttp.dll, winhttp-original.dll loaded");

                    break;
                }

                originalModule = NtdllProxy::LoadLibraryExW_Ldr(L"winhttp.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);

                if (originalModule != nullptr && !_passThruMode)
                    LOG_INFO("OptiScaler working as winhttp.dll, system dll loaded");

            } while (false);

            if (originalModule != nullptr)
            {
                dllNames.push_back("winhttp.dll");
                dllNames.push_back("winhttp");
                dllNamesW.push_back(L"winhttp.dll");
                dllNamesW.push_back(L"winhttp");

                shared.LoadOriginalLibrary(originalModule);
                winhttp.LoadOriginalLibrary(originalModule);
                modeFound = true;
            }
            else
            {
                if (!_passThruMode)
                    LOG_ERROR("OptiScaler can't find original winhttp.dll!");
            }

            break;
        }

        // dxgi.dll
        if (lCaseFilename == "dxgi.dll")
        {
            do
            {
                auto pluginFilePath = pluginPath / L"dxgi.dll";
                originalModule = NtdllProxy::LoadLibraryExW_Ldr(pluginFilePath.wstring().c_str(), NULL, 0);

                if (originalModule != nullptr)
                {
                    if (!_passThruMode)
                        LOG_INFO("OptiScaler working as dxgi.dll, original dll loaded from plugin folder");

                    break;
                }

                originalModule = NtdllProxy::LoadLibraryExW_Ldr(L"dxgi-original.dll", NULL, 0);

                if (originalModule != nullptr)
                {
                    if (!_passThruMode)
                        LOG_INFO("OptiScaler working as dxgi.dll, dxgi-original.dll loaded");

                    break;
                }

                originalModule = NtdllProxy::LoadLibraryExW_Ldr(L"dxgi.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);

                if (originalModule != nullptr && !_passThruMode)
                    LOG_INFO("OptiScaler working as dxgi.dll, system dll loaded");

            } while (false);

            if (originalModule != nullptr)
            {
                dllNames.push_back("dxgi.dll");
                dllNames.push_back("dxgi");
                dllNamesW.push_back(L"dxgi.dll");
                dllNamesW.push_back(L"dxgi");

                DxgiProxy::Init(originalModule);
                dxgi.LoadOriginalLibrary(originalModule);

                State::Instance().workingMode = WorkingMode::Dxgi;
                modeFound = true;
            }
            else
            {
                if (!_passThruMode)
                    LOG_ERROR("OptiScaler can't find original dxgi.dll!");
            }

            break;
        }

        // d3d12.dll
        if (lCaseFilename == "d3d12.dll")
        {
            do
            {
                // Moved here to cover agility sdk
                if (!_passThruMode)
                {
                    NtdllHooks::Hook();
                    KernelHooks::HookBase();
                }

                auto pluginFilePath = pluginPath / L"d3d12.dll";
                originalModule = NtdllProxy::LoadLibraryExW_Ldr(pluginFilePath.wstring().c_str(), NULL, 0);
                if (originalModule != nullptr)
                {
                    if (!_passThruMode)
                        LOG_INFO("OptiScaler working as d3d12.dll, original dll loaded from plugin folder");

                    break;
                }

                originalModule = NtdllProxy::LoadLibraryExW_Ldr(L"d3d12-original.dll", NULL, 0);
                if (originalModule != nullptr)
                {
                    if (!_passThruMode)
                        LOG_INFO("OptiScaler working as d3d12.dll, d3d12-original.dll loaded");

                    break;
                }

                originalModule = NtdllProxy::LoadLibraryExW_Ldr(L"d3d12.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);

                if (originalModule != nullptr && !_passThruMode)
                    LOG_INFO("OptiScaler working as d3d12.dll, system dll loaded");

            } while (false);

            if (originalModule != nullptr)
            {
                dllNames.push_back("d3d12.dll");
                dllNames.push_back("d3d12");
                dllNamesW.push_back(L"d3d12.dll");
                dllNamesW.push_back(L"d3d12");

                D3d12Proxy::Init(originalModule);
                d3d12.LoadOriginalLibrary(originalModule);

                State::Instance().workingMode = WorkingMode::D3d12;

                modeFound = true;
            }
            else
            {
                if (!_passThruMode)
                    LOG_ERROR("OptiScaler can't find original d3d12.dll!");
            }

            break;
        }

        // d3d9.dll
        if (lCaseFilename == "d3d9.dll")
        {
            do
            {
                auto pluginFilePath = pluginPath / L"d3d9.dll";
                originalModule = NtdllProxy::LoadLibraryExW_Ldr(pluginFilePath.wstring().c_str(), NULL, 0);
                if (originalModule != nullptr)
                {
                    if (!_passThruMode)
                        LOG_INFO("OptiScaler working as d3d9.dll, original dll loaded from plugin folder");

                    break;
                }

                originalModule = NtdllProxy::LoadLibraryExW_Ldr(L"d3d9-original.dll", NULL, 0);
                if (originalModule != nullptr)
                {
                    if (!_passThruMode)
                        LOG_INFO("OptiScaler working as d3d9.dll, d3d9-original.dll loaded");

                    break;
                }

                originalModule = NtdllProxy::LoadLibraryExW_Ldr(L"d3d9.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);

                if (originalModule != nullptr && !_passThruMode)
                    LOG_INFO("OptiScaler working as d3d9.dll, system dll loaded");

            } while (false);

            if (originalModule != nullptr)
            {
                dllNames.push_back("d3d9.dll");
                dllNames.push_back("d3d9");
                dllNamesW.push_back(L"d3d9.dll");
                dllNamesW.push_back(L"d3d9");

                d3d9.LoadOriginalLibrary(originalModule);
                D3D9Hooks::Init(originalModule);
                d3d9Module = originalModule;

                State::Instance().workingMode = WorkingMode::D3d9;

                modeFound = true;
            }
            else
            {
                if (!_passThruMode)
                    LOG_ERROR("OptiScaler can't find original d3d9.dll!");
            }

            break;
        }

    } while (false);

    // Work as a dummy dll
    if (_passThruMode)
        return;

    if (!modeFound)
    {
        LOG_ERROR("Unsupported dll name: {0}", filename);
        return;
    }

    Config::Instance()->CheckUpscalerFiles();

    // Intel Extension Framework
    if (Config::Instance()->UESpoofIntelAtomics64.value_or_default())
    {
        HMODULE igdext = NtdllProxy::LoadLibraryExW_Ldr(L"igdext64.dll", NULL, 0);

        if (igdext == nullptr)
        {
            auto paths = Util::GetDriverStore();

            for (const auto& [luid, path] : paths)
            {
                auto dllPath = path / L"igdext64.dll";
                LOG_DEBUG("Trying to load: {}", wstring_to_string(dllPath.c_str()));
                igdext = NtdllProxy::LoadLibraryExW_Ldr(dllPath.c_str(), NULL, 0);

                if (igdext != nullptr)
                {
                    LOG_INFO(L"igdext64.dll loaded from {}", dllPath.wstring());
                    break;
                }
            }
        }
        else
        {
            LOG_INFO("igdext64.dll loaded from game folder");
        }

        if (igdext != nullptr)
            IGDExtProxy::Init(igdext);
        else
            LOG_ERROR("Failed to load igdext64.dll");
    }

    // DXGI
    if (DxgiProxy::Module() == nullptr)
    {
        LOG_DEBUG("Check for dxgi");
        HMODULE dxgiModule = nullptr;
        dxgiModule = GetDllNameWModule(&dxgiNamesW);
        if (dxgiModule != nullptr)
        {
            LOG_DEBUG("dxgi.dll already in memory");

            DxgiProxy::Init(dxgiModule);
            DxgiHooks::Hook();
        }
    }
    else
    {
        LOG_DEBUG("dxgi.dll already in memory");
        DxgiHooks::Hook();
    }

    // DirectX 12
    if (D3d12Proxy::Module() == nullptr)
    {
        // Moved here to cover agility sdk
        KernelHooks::HookBase();
        NtdllHooks::Hook();

        LOG_DEBUG("Check for d3d12");
        HMODULE d3d12Module = nullptr;
        d3d12Module = GetDllNameWModule(&dx12NamesW);
        if (Config::Instance()->OverlayMenu.value_or_default() && d3d12Module != nullptr)
        {
            LOG_DEBUG("d3d12.dll already in memory");
            D3d12Proxy::Init(d3d12Module);
            D3D12Hooks::Hook();
        }
    }
    else
    {
        LOG_DEBUG("d3d12.dll already in memory");
        D3D12Hooks::Hook();
    }

    if (D3d12Proxy::Module() == nullptr && State::Instance().gameQuirks & GameQuirk::LoadD3D12Manually)
    {
        LOG_DEBUG("Loading d3d12.dll manually");
        D3d12Proxy::Init();
        D3D12Hooks::Hook();
    }

    d3d12AgilityModule = GetDllNameWModule(&dx12agilityNamesW);
    if (d3d12AgilityModule != nullptr)
    {
        LOG_DEBUG("D3D12Core.dll already in memory");
        D3D12Hooks::HookAgility(d3d12AgilityModule);
    }

    if (d3d12AgilityModule == nullptr && State::Instance().gameQuirks & GameQuirk::LoadD3D12Manually)
    {
        auto path = Util::ExePath().parent_path() / L"D3D12" / L"D3D12Core.dll";
        d3d12AgilityModule = NtdllProxy::LoadLibraryExW_Ldr(path.c_str(), NULL, 0);

        if (d3d12AgilityModule == nullptr && Config::Instance()->FsrAgilitySDKUpgrade.value_or_default())
        {
            path = optiDllPath / L"D3D12_OptiScaler" / L"D3D12Core.dll";
            d3d12AgilityModule = NtdllProxy::LoadLibraryExW_Ldr(path.c_str(), NULL, 0);
        }

        if (d3d12AgilityModule == nullptr)
        {
            d3d12AgilityModule = NtdllProxy::LoadLibraryExW_Ldr(L"D3D12Core.dll", NULL, 0);
        }

        if (d3d12AgilityModule != nullptr)
        {
            LOG_DEBUG("D3D12Core.dll loaded");
            D3D12Hooks::HookAgility(d3d12AgilityModule);
        }
    }

    // DirectX 11
    d3d11Module = GetDllNameWModule(&dx11NamesW);
    if ((Config::Instance()->OverlayMenu.value_or_default() ||
         Config::Instance()->FGOutput.value_or_default() == FGOutput::SuperMotion) &&
        d3d11Module != nullptr)
    {
        LOG_DEBUG("d3d11.dll already in memory");
        D3D11Hooks::Hook(d3d11Module);
    }

    // DirectX 9
    if (State::Instance().workingMode != WorkingMode::D3d9)
    {
        d3d9Module = GetDllNameWModule(&dx9NamesW);
        if (d3d9Module != nullptr && (Config::Instance()->OverlayMenu.value_or_default() ||
                                      Config::Instance()->FGOutput.value_or_default() == FGOutput::SuperMotion))
        {
            LOG_DEBUG("d3d9.dll already in memory");
            D3D9Hooks::Hook(d3d9Module);
        }
    }

    // Vulkan
    if (State::Instance().isRunningOnLinux || State::Instance().gameQuirks & GameQuirk::LoadVulkanManually)
    {
        vulkanModule = NtdllProxy::LoadLibraryExW_Ldr(L"vulkan-1.dll", NULL, 0);
        LOG_DEBUG("Loading vulkan-1.dll for Linux, result: {:X}", (size_t) vulkanModule);
    }
    else
    {
        vulkanModule = GetDllNameWModule(&vkNamesW);
    }

    if (vulkanModule != nullptr)
    {
        LOG_DEBUG("Hooking vulkan-1.dll");
        VulkanHooks::Hook(vulkanModule);
    }

    // NVAPI
    // Doesn't seem to like GetModuleHandle for some reason, so call our load to make sure
    if (GetDllNameWModule(&nvapiNamesW) != nullptr)
    {
        // This hooks nvapi as well when possible
        auto nvapi64 = LibraryLoadHooks::LoadNvApi();
    }

    // GDI32
    hookGdi32();

    // Wintrust
    hookWintrust();

    // Crypt32
    hookCrypt32();

    // Advapi32
    if (Config::Instance()->DxgiSpoofing.value_or_default() ||
        Config::Instance()->StreamlineSpoofing.value_or_default())
    {
        hookAdvapi32();
    }

    // User32
    if (Config::Instance()->SpoofUser32.value_or_default())
    {
        User32Spoofing::Hook();
    }

    // hook streamline right away if it's already loaded
    HMODULE slModule = nullptr;
    slModule = GetDllNameWModule(&slInterposerNamesW);
    if (slModule != nullptr)
    {
        LOG_DEBUG("sl.interposer.dll already in memory");
        StreamlineHooks::hookInterposer(slModule);
        slInterposerModule = slModule;
    }

    HMODULE slDlss = nullptr;
    slDlss = GetDllNameWModule(&slDlssNamesW);
    if (slDlss != nullptr)
    {
        State::Instance().postCodes |= PostCode::SlPluginsAlreadyInMemory;
        LOG_WARN("sl.dlss.dll already in memory");
        StreamlineHooks::hookDlss(slDlss);
    }

    HMODULE slDlssd = GetDllNameWModule(&slDlssdNamesW);
    if (slDlssd != nullptr)
    {
        State::Instance().postCodes |= PostCode::SlPluginsAlreadyInMemory;
        LOG_WARN("sl.dlss_d.dll already in memory");
        StreamlineHooks::hookDlssd(slDlssd);
    }

    HMODULE slDlssg = nullptr;
    slDlssg = GetDllNameWModule(&slDlssgNamesW);
    if (slDlssg != nullptr)
    {
        State::Instance().postCodes |= PostCode::SlPluginsAlreadyInMemory;
        LOG_WARN("sl.dlss_g.dll already in memory");
        StreamlineHooks::hookDlssg(slDlssg);
    }

    HMODULE slReflex = nullptr;
    slReflex = GetDllNameWModule(&slReflexNamesW);
    if (slReflex != nullptr)
    {
        State::Instance().postCodes |= PostCode::SlPluginsAlreadyInMemory;
        LOG_WARN("sl.reflex.dll already in memory");
        StreamlineHooks::hookReflex(slReflex);
    }

    HMODULE slPcl = nullptr;
    slPcl = GetDllNameWModule(&slPclNamesW);
    if (slPcl != nullptr)
    {
        State::Instance().postCodes |= PostCode::SlPluginsAlreadyInMemory;
        LOG_WARN("sl.pcl.dll already in memory");
        StreamlineHooks::hookPcl(slPcl);
    }

    HMODULE slCommon = nullptr;
    slCommon = GetDllNameWModule(&slCommonNamesW);
    if (slCommon != nullptr)
    {
        State::Instance().postCodes |= PostCode::SlPluginsAlreadyInMemory;
        LOG_WARN("sl.common.dll already in memory");
        StreamlineHooks::hookCommon(slCommon);
    }

    // XeSS
    HMODULE xessModule = nullptr;
    xessModule = GetDllNameWModule(&xessNamesW);
    if (xessModule != nullptr)
    {
        LOG_DEBUG("libxess.dll already in memory");
        XeSSProxy::InitXeSS(xessModule);
    }

    HMODULE xessDx11Module = nullptr;
    xessDx11Module = GetDllNameWModule(&xessDx11NamesW);
    if (xessDx11Module != nullptr)
    {
        LOG_DEBUG("libxess_dx11.dll already in memory");
        XeSSProxy::InitXeSSDx11(xessDx11Module);
    }

    // NVNGX
    HMODULE nvngxModule = nullptr;
    nvngxModule = GetDllNameWModule(&nvngxNamesW);
    if (nvngxModule != nullptr)
    {
        LOG_DEBUG("nvngx.dll already in memory");
        NVNGXProxy::InitNVNGX(nvngxModule);
    }

    // FFX Dx12
    HMODULE ffxDx12Module = nullptr;
    ffxDx12Module = GetDllNameWModule(&ffxDx12NamesW);
    if (ffxDx12Module != nullptr)
    {
        LOG_DEBUG("amd_fidelityfx_dx12.dll already in memory");
        FfxApiProxy::InitFfxDx12(ffxDx12Module);
    }

    HMODULE ffxDx12SRModule = nullptr;
    ffxDx12SRModule = GetDllNameWModule(&ffxDx12UpscalerNamesW);
    if (ffxDx12SRModule != nullptr)
    {
        LOG_DEBUG("amd_fidelityfx_upscaler_dx12.dll already in memory");
        FfxApiProxy::InitFfxDx12_SR(ffxDx12SRModule);
    }

    HMODULE ffxDx12FGModule = nullptr;
    ffxDx12FGModule = GetDllNameWModule(&ffxDx12FGNamesW);
    if (ffxDx12FGModule != nullptr)
    {
        LOG_DEBUG("amd_fidelityfx_framegeneration_dx12.dll already in memory");
        FfxApiProxy::InitFfxDx12_FG(ffxDx12FGModule);
    }

    HMODULE ffxDx12DenoiserModule = nullptr;
    ffxDx12DenoiserModule = GetDllNameWModule(&ffxDx12DenoiserNamesW);
    if (ffxDx12DenoiserModule != nullptr)
    {
        LOG_DEBUG("amd_fidelityfx_denoiser_dx12.dll already in memory");
        FfxApiProxy::InitFfxDx12_Denoiser(ffxDx12DenoiserModule);
    }

    HMODULE ffxDx12RadianceModule = nullptr;
    ffxDx12RadianceModule = GetDllNameWModule(&ffxDx12RadianceNamesW);
    if (ffxDx12RadianceModule != nullptr)
    {
        LOG_DEBUG("amd_fidelityfx_radiancecache_dx12.dll already in memory");
        FfxApiProxy::InitFfxDx12_Radiance(ffxDx12RadianceModule);
    }

    // FFX Vulkan
    HMODULE ffxVkModule = nullptr;
    ffxVkModule = GetDllNameWModule(&ffxVkNamesW);
    if (ffxVkModule != nullptr)
    {
        LOG_DEBUG("amd_fidelityfx_vk.dll already in memory");
        FfxApiProxy::InitFfxVk(ffxVkModule);
    }

    HMODULE ffxVkSRModule = nullptr;
    ffxVkSRModule = GetDllNameWModule(&ffxVkUpscalerNamesW);
    if (ffxVkSRModule != nullptr)
    {
        LOG_DEBUG("amd_fidelityfx_upscaler_vk.dll already in memory");
        FfxApiProxy::InitFfxVk_SR(ffxVkSRModule);
    }

    HMODULE ffxVkFGModule = nullptr;
    ffxVkFGModule = GetDllNameWModule(&ffxVkFGNamesW);
    if (ffxVkFGModule != nullptr)
    {
        LOG_DEBUG("amd_fidelityfx_framegeneration_vk.dll already in memory");
        FfxApiProxy::InitFfxVk_FG(ffxVkFGModule);
    }

    // Hook kernel32 methods
    if (!Config::Instance()->EarlyHooking.value_or_default())
    {
        NtdllHooks::Hook();
        KernelHooks::Hook();
    }

    auto gameAgilityVersion = CheckAgilitySDK(exeModule);
    if (State::Instance().isWindows10 && !State::Instance().isRunningOnLinux &&
        !Config::Instance()->FsrAgilitySDKUpgrade.has_value())
    {
        if (gameAgilityVersion < customD3D12SDKVersion)
        {
            LOG_INFO("Enabling AgilitySDKUpgrade");
            Config::Instance()->FsrAgilitySDKUpgrade.set_volatile_value(true);
        }
    }

    // For Agility SDK Upgrade
    if (Config::Instance()->FsrAgilitySDKUpgrade.value_or_default())
    {
        RunAgilityUpgrade(GetDllNameWModule(&dx12NamesW));
    }

    if ((ShouldLoadSpecialK() || ShouldLoadReShade()) && (!_staticLoad || !HookExeEntry()))
        LoadInjectedDlls();

    // Luma's device can't be created under the loader lock, without the entry hook the first factory does it
    if (_staticLoad && ShouldLoadForLuma())
        HookExeEntry();

    // Version check
    if (Config::Instance()->CheckForUpdate.value_or_default())
        VersionCheck::Start();

    return;
}

static void printQuirks(flag_set<GameQuirk>& quirks)
{
    auto state = &State::Instance();
    std::vector<std::string> stringQuirks;

    if (quirks & GameQuirk::CyberpunkHudlessState)
        stringQuirks.push_back("Fixing DLSSG's hudless state in Cyberpunk");

    if (quirks & GameQuirk::FSRFGHudlessMismatchFixup)
        stringQuirks.push_back("FSR FG hudless mismatch fixup");

    if (quirks & GameQuirk::SkipFsr3Method)
        stringQuirks.push_back("Skipping first FSR 3 method");

    if (quirks & GameQuirk::LoadD3D12Manually)
        stringQuirks.push_back("Load d3d12.dll");

    if (quirks & GameQuirk::KernelBaseHooks)
        stringQuirks.push_back("Enable KernelBase hooks");

    if (quirks & GameQuirk::VulkanDLSSBarrierFixup)
        stringQuirks.push_back("Fix DLSS/DLSSG barriers on Vulkan");

    if (quirks & GameQuirk::ForceUnrealEngine)
        stringQuirks.push_back("Force detected engine as Unreal Engine");

    if (quirks & GameQuirk::NoFSRFGFirstSwapchain)
        stringQuirks.push_back("Skip turning the first swapchain created into an FSR swapchain");

    if (quirks & GameQuirk::FixSlSimulationMarkers)
        stringQuirks.push_back("Correct simulation start marker's frame id");

    if (quirks & GameQuirk::HitmanReflexHacks)
        stringQuirks.push_back("Hack for broken Hitman reflex");

    if (quirks & GameQuirk::SkipD3D11FeatureLevelElevation)
        stringQuirks.push_back("Skipping D3D11 feature level elevation, native FSR3.1 will be disabled!");

    if (quirks & GameQuirk::CreateD3D12DeviceForLuma)
        stringQuirks.push_back("Create D3D12 device for Luma before loading Reshade");

    if (quirks & GameQuirk::LoadVulkanManually)
        stringQuirks.push_back("Load vulkan-1.dll");

    if (quirks & GameQuirk::ForceCreateD3D12Device)
        stringQuirks.push_back("Force create D3D12 device for w/Dx12");

    if (quirks & GameQuirk::ForceDepthD32S8)
        stringQuirks.push_back("Force depth as D32S8");

    if (quirks & GameQuirk::PregmataFixDLSSModes)
        stringQuirks.push_back("Fix DLSS quality selection in Pragmata");

    if (quirks & GameQuirk::IgnoreValidUntilEvaluateForFG)
        stringQuirks.push_back("Ignore ValidUntilEvaluate resources for FG");

    if (quirks & GameQuirk::IgnoreTagsWithoutHudlessForFG)
        stringQuirks.push_back("Ignore tagging calls that lack Hudless resource for FG");

    if (quirks & GameQuirk::ForceFGRenderSizeMVs)
        stringQuirks.push_back("Force FG render size motion vectors");

    if (quirks & GameQuirk::CreateSLOnThe2ndDevice)
        stringQuirks.push_back("Create SL on the 2nd device");

    if (quirks & GameQuirk::XeFGCameraMotionFill)
        stringQuirks.push_back("Fill XeFG input motion vectors with camera motion");

    if (quirks & GameQuirk::DLSSGFrameLatencyWaitable)
        stringQuirks.push_back("Request frame latency waitable swapchain for DLSSG");

    if (quirks & GameQuirk::HideFsr4)
        stringQuirks.push_back("Hide FSR 4 from the game's FFX version list");

    if (quirks & GameQuirk::ExtendedSearch)
        stringQuirks.push_back("Extended DLL search");

    state->detectedQuirks.append_range(stringQuirks);
    for (auto& stringQuirk : stringQuirks)
        spdlog::info("Quirk: {}", stringQuirk);

    return;
}

static void CheckQuirks(bool isNvidia)
{
    Util::GetExeInfo();

    wchar_t hostGameExe[260] = {};
    if (GetEnvironmentVariableW(L"NODIX_HOST_GAME_EXE", hostGameExe, 260) > 0 && hostGameExe[0] != L'\0')
    {
        const std::string gameUtf8 = wstring_to_string(std::wstring(hostGameExe));
        State::Instance().gameExe = gameUtf8;
        State::Instance().gameName = gameUtf8;
    }

    LOG_INFO("Game's Exe: {0}", State::Instance().gameExe);
    LOG_INFO("Game Name: {0}", State::Instance().gameName);
    LOG_INFO("Game Version: {0}", State::Instance().gameVersion);
    LOG_INFO("Game Engine: {0}", magic_enum::enum_name(State::Instance().gameEngine));

#ifndef _DEBUG
    // Hash is very slow on Debug builds + we don't need to check our own hashes
    if (Config::Instance()->LogToFile.value_or_default() && Config::Instance()->LogLevel.value_or_default() == 0)
    {
        SHA1 checksum;
        std::ifstream file(Util::ExePath(), std::ios::binary);

        checksum.update(file);
        const std::string hash = checksum.final();

        LOG_TRACE("Game's Exe SHA1: {}", hash);
    }
#endif

    GameConfigContext context;
    context.isNvidia = isNvidia;

    auto quirks = ApplyGameConfigs(State::Instance().gameExe, context);

    // For Luma, we assume if Luma addon in game folder it's used
    const auto dir = Util::ExePath().parent_path();
    bool lumaDetected = false;

    for (const auto& entry : std::filesystem::directory_iterator(dir))
    {
        if (!entry.is_regular_file())
            continue;

        const auto& path = entry.path();
        if (path.extension() == L".addon" || path.extension() == L".addon64")
        {
            const auto fname = Util::ToLower(path.filename().wstring());

            // starts with "luma-" or "dlaa-inject"
            if ((fname.rfind(L"luma-", 0) == 0) || (fname.rfind(L"dlaa-inject", 0) == 0))
            {
                lumaDetected = true;
                break;
            }
        }
    }

    if (lumaDetected)
    {
        if (!Config::Instance()->DxgiSpoofing.has_value())
        {
            LOG_INFO("Luma detected, disabling DxgiSpoofing");
            State::Instance().detectedQuirks.push_back("Luma detected, disabling DxgiSpoofing");
            Config::Instance()->DxgiSpoofing.set_volatile_value(false);
        }

        if (!Config::Instance()->DontUseNTShared.has_value())
        {
            LOG_INFO("Luma detected, enabling DontUseNTShared");
            State::Instance().detectedQuirks.push_back("Luma detected, enabling DontUseNTShared");
            Config::Instance()->DontUseNTShared.set_volatile_value(true);
        }

        if (!Config::Instance()->CreateD3D12DeviceForLuma.has_value())
        {
            quirks |= GameQuirk::LoadD3D12Manually;

            if (Config::Instance()->LoadReShade.value_or_default())
            {
                Config::Instance()->CreateD3D12DeviceForLuma.set_volatile_value(true);
                quirks |= GameQuirk::CreateD3D12DeviceForLuma;
            }
        }
    }

    // For Sekiro TSR
    if (std::filesystem::exists(Util::ExePath().parent_path() / L"SekiroTSRLoader.addon"))
    {
        if (!Config::Instance()->DxgiSpoofing.has_value())
        {
            LOG_INFO("Sekiro TSR detected, disabling DxgiSpoofing");
            State::Instance().detectedQuirks.push_back("Luma UE detected, disabling DxgiSpoofing");
            Config::Instance()->DxgiSpoofing.set_volatile_value(false);
        }

        if (!Config::Instance()->DontUseNTShared.has_value())
        {
            LOG_INFO("Sekiro TSR detected, enabling DontUseNTShared");
            State::Instance().detectedQuirks.push_back("Sekiro TSR detected, enabling DontUseNTShared");
            Config::Instance()->DontUseNTShared.set_volatile_value(true);
        }

        if (!Config::Instance()->CreateD3D12DeviceForLuma.has_value())
        {
            quirks |= GameQuirk::LoadD3D12Manually;

            if (Config::Instance()->LoadReShade.value_or_default())
            {
                Config::Instance()->CreateD3D12DeviceForLuma.set_volatile_value(true);
                quirks |= GameQuirk::CreateD3D12DeviceForLuma;
            }
        }
    }

    // if (!Config::Instance()->DxgiFactoryWrapping.has_value() && Config::Instance()->LoadReShade.value_or_default() &&
    //     quirks & GameQuirk::CreateD3D12DeviceForLuma && State::Instance().activeFgInput != FGInput::NoFG &&
    //     State::Instance().activeFgInput != FGInput::NvngxFG)
    //{
    //     Config::Instance()->DxgiFactoryWrapping.set_volatile_value(true);
    //     State::Instance().detectedQuirks.push_back("Factory wrapping enabled due to delayed ReShade + FG");
    //     LOG_INFO("Factory wrapping enabled due to delayed ReShade + FG");
    // }

    if (Config::Instance()->LoadSpecialK.value_or_default() && State::Instance().activeFgInput != FGInput::NoFG &&
        State::Instance().activeFgInput != FGInput::NvngxFG)
    {
        Config::Instance()->LoadSpecialK.set_volatile_value(false);
        State::Instance().detectedQuirks.push_back("FG Inputs are enabled, LoadSpecialK disabled");
        LOG_INFO("FG Inputs are enabled, LoadSpecialK disabled");
    }

    State::Instance().gameQuirks = quirks;

    printQuirks(quirks);
}

void CheckForExcludedProcess()
{
    std::wstring exeLower = Util::ExePath().filename().wstring();
    std::transform(exeLower.begin(), exeLower.end(), exeLower.begin(), ::towlower);

    // If target process is set, only that process is hooked
    if (Config::Instance()->TargetProcess.has_value())
    {
        // Config reads string as lowercase already
        std::wstring targetProcess = Config::Instance()->TargetProcess.value();

        if (exeLower != targetProcess)
        {
            _passThruMode = true;
            return;
        }
    }

    // Config reads string as lowercase already
    static const std::wstring exclusionList = Config::Instance()->ProcessExclusionList.value_or_default() + L"|";

    static std::vector<std::wstring> exclusions = []()
    {
        std::vector<std::wstring> result;
        size_t start = 0, end;

        while ((end = exclusionList.find(L'|', start)) != std::wstring::npos)
        {
            result.emplace_back(exclusionList.substr(start, end - start));
            start = end + 1;
        }
        return result;
    }();

    for (auto& e : exclusions)
    {
        if (exeLower == e)
        {
            _passThruMode = true;
            return;
        }
    }

    _passThruMode = false;
}

void CheckMemoryForProxies()
{
    FfxApiProxy::InitFfxDx12();
    FfxApiProxy::InitFfxDx12_SR();
    FfxApiProxy::InitFfxDx12_FG();
    FfxApiProxy::InitFfxDx12_Denoiser();
    FfxApiProxy::InitFfxDx12_Radiance();

    // Only the game's XeFG already in memory, the one OptiScaler loads next is hooked once the game loads it too
    auto gameXeFG = KernelBaseProxy::GetModuleHandleW_()(L"libxess_fg.dll");

    XeSSProxy::InitXeSS();
    XeSSProxy::InitXeSSDx11();
    XeFGProxy::InitXeFG();
    XeLLProxy::InitXeLL();
    XeFGInputs::Hook(gameXeFG);

    NVNGXProxy::InitNVNGX();
}

DWORD WINAPI getGpuInfo(LPVOID hModuleVoid)
{
    // TODO: dxvk deadlocks when the game and identify gpu calls create at the same time
    // Sleep(1000);

    auto primaryGpu = IdentifyGpu::getPrimaryGpu();

    // We don't yet know if the GPU supports FSR 4 so hook any AMD
    if (primaryGpu.vendorId == VendorId::AMD)
        Amdxc64Hooks::Init();

    else if (IsFsr4Int8(Config::Instance()->Fsr4GpuSupport.value_or_default()))
    {
        // We need spoofing hooks for FFX but want to avoid spoofing for the rest of the game
        if (!Config::Instance()->DxgiSpoofing.value_or_default())
        {
            std::wstring wname = string_to_wstring(primaryGpu.name);
            Config::Instance()->SpoofedVendorId.set_volatile_value(primaryGpu.vendorId);
            Config::Instance()->SpoofedDeviceId.set_volatile_value(primaryGpu.deviceId);
            Config::Instance()->SpoofedGPUName.set_volatile_value(wname);
        }

        Config::Instance()->DxgiSpoofing.set_volatile_value(true);
    }

    // If DX12 already loaded then grab the full GPU info right away
    if (hModuleVoid)
        IdentifyGpu::updateD3d12Capabilities();

    return 0;
}

// NODIX r134: NODIX_CRASH_TRACE=1 - the first access violation's stack (module + offset each frame, unwound from the
// faulting context) is written to nodix_crash.txt beside OptiScaler, for a crash with no dump. Off unless asked for.
static wchar_t g_nodixCrashFile[MAX_PATH] = {};

static bool NodixReadStack(DWORD64 at, DWORD64* value)
{
    __try
    {
        *value = *reinterpret_cast<const DWORD64*>(at);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

static void NodixCrashFrame(FILE* f, int index, DWORD64 pc)
{
    HMODULE module = nullptr;
    wchar_t name[MAX_PATH] = L"?";
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(pc), &module) &&
        module != nullptr)
        GetModuleFileNameW(module, name, MAX_PATH);
    const wchar_t* shortName = wcsrchr(name, L'\\') ? wcsrchr(name, L'\\') + 1 : name;
    fwprintf(f, L"%2d  %ls+0x%llX\n", index, shortName,
             static_cast<unsigned long long>(module ? pc - reinterpret_cast<DWORD64>(module) : pc));
}

static LONG CALLBACK NodixCrashTrace(EXCEPTION_POINTERS* ep)
{
    if (ep == nullptr || ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
        return EXCEPTION_CONTINUE_SEARCH;
    static LONG once = 0;
    if (InterlockedExchange(&once, 1) != 0)
        return EXCEPTION_CONTINUE_SEARCH;

    FILE* f = nullptr;
    if (_wfopen_s(&f, g_nodixCrashFile, L"w") != 0 || f == nullptr)
        return EXCEPTION_CONTINUE_SEARCH;
    fwprintf(f, L"access violation (%s 0x%llX), thread %lu\n",
             ep->ExceptionRecord->ExceptionInformation[0] ? L"write" : L"read",
             static_cast<unsigned long long>(ep->ExceptionRecord->ExceptionInformation[1]), GetCurrentThreadId());

    CONTEXT ctx = *ep->ContextRecord;
    for (int i = 0; i < 48 && ctx.Rip != 0; ++i)
    {
        NodixCrashFrame(f, i, ctx.Rip);
        DWORD64 imageBase = 0;
        auto entry = RtlLookupFunctionEntry(ctx.Rip, &imageBase, nullptr);
        if (entry == nullptr)
        {
            DWORD64 ret = 0;
            if (!NodixReadStack(ctx.Rsp, &ret))
                break;
            ctx.Rip = ret;
            ctx.Rsp += 8;
            continue;
        }
        PVOID handlerData = nullptr;
        DWORD64 establisher = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, ctx.Rip, entry, &ctx, &handlerData, &establisher, nullptr);
    }
    fclose(f);
    return EXCEPTION_CONTINUE_SEARCH;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved)
{
    switch (ul_reason_for_call)
    {
    case DLL_PROCESS_ATTACH:
    {
        DisableThreadLibraryCalls(hModule);

        {
            wchar_t trace[8] = {};
            if (GetEnvironmentVariableW(L"NODIX_CRASH_TRACE", trace, 8) > 0 && trace[0] == L'1' &&
                GetModuleFileNameW(hModule, g_nodixCrashFile, MAX_PATH) > 0)
            {
                if (wchar_t* slash = wcsrchr(g_nodixCrashFile, L'\\'))
                    *(slash + 1) = L'\0';
                wcscat_s(g_nodixCrashFile, L"nodix_crash.txt");
                AddVectoredExceptionHandler(1, NodixCrashTrace);
            }
        }

        // Only a static load runs before the exe entry
        _staticLoad = lpReserved != nullptr;

        HMODULE handle = nullptr;
        OSVERSIONINFOW winVer { 0 };

        State::Instance().startTime = std::chrono::steady_clock::now();

        dllModule = hModule;
        exeModule = GetModuleHandle(nullptr);
        processId = GetCurrentProcessId();

        // Main Opti DLL path
        if (!Config::Instance()->MainDllPath.has_value())
        {
            Config::Instance()->MainDllPath.set_volatile_value(L"OptiScaler");
        }

        if (std::filesystem::path mainDllPath(Config::Instance()->MainDllPath.value()); mainDllPath.is_relative())
        {
            Config::Instance()->MainDllPath.set_volatile_value(Util::DllPath().parent_path() / mainDllPath);
        }

        // If path is invalid or doesn't exist, use Opti's folder as main
        if (!std::filesystem::exists(Config::Instance()->MainDllPath.value()) ||
            !std::filesystem::is_directory(Config::Instance()->MainDllPath.value()))
        {
            Config::Instance()->MainDllPath.set_volatile_value(Util::DllPath().parent_path());
        }

        // Clean up path
        Config::Instance()->MainDllPath.set_volatile_value(
            std::filesystem::absolute(Config::Instance()->MainDllPath.value()));

        // If path is not set or incorrect
        if (!Config::Instance()->PluginPath.has_value() ||
            (!std::filesystem::exists(Config::Instance()->PluginPath.value()) ||
             !std::filesystem::is_directory(Config::Instance()->PluginPath.value())))
        {
            Config::Instance()->PluginPath.set_volatile_value(
                std::filesystem::path(Config::Instance()->MainDllPath.value()) / L"plugins");
        }

        CheckForExcludedProcess();

        if (_passThruMode)
        {
            NtdllProxy::Init();
            KernelBaseProxy::Init();
            Kernel32Proxy::Init();

            CheckWorkingMode();
            return true;
        }

#ifdef _DEBUG // VER_PRE_RELEASE
        // Enable file logging for pre builds
        Config::Instance()->LogToFile.set_volatile_value(true);

        // Set log level to debug
        if (Config::Instance()->LogLevel.value_or_default() > 1)
            Config::Instance()->LogLevel.set_volatile_value(1);
#endif

        PrepareLogger();

        spdlog::warn("{0} loaded", BuildInfo::ProductName());
        spdlog::warn("---------------------------------");
        spdlog::warn("OptiScaler is freely downloadable from");
        spdlog::warn("GitHub : https://github.com/optiscaler/OptiScaler/releases");
        spdlog::warn("Nexus  : https://www.nexusmods.com/site/mods/986");
        spdlog::warn("If you paid for these files, you've been scammed!");
        spdlog::warn("DO NOT USE IN MULTIPLAYER GAMES");
        spdlog::info("");
        spdlog::info("LogLevel: {}", Config::Instance()->LogLevel.value_or_default());

        CustomProviders::ResolveAll();

        spdlog::info("");
        if (Util::GetRealWindowsVersion(winVer))
            spdlog::info("Windows version: {} ({}.{}.{})", Util::GetWindowsName(winVer), winVer.dwMajorVersion,
                         winVer.dwMinorVersion, winVer.dwBuildNumber, winVer.dwPlatformId);
        else
            spdlog::warn("Can't read windows version");

        State::Instance().isWindows10 = winVer.dwMajorVersion == 10 && winVer.dwBuildNumber < 22000;

        spdlog::info("");

        spdlog::info("Config parameters:");
        for (const std::string& l : Config::Instance()->GetConfigLog())
            spdlog::info(l);

        spdlog::info("");
        spdlog::info("Setting DllPath to {}", wstring_to_string(Config::Instance()->MainDllPath.value()));
        spdlog::info("");

#ifdef VER_PRE_RELEASE
        spdlog::info("Pre-release build, disabling update checks");
        Config::Instance()->CheckForUpdate.set_volatile_value(false);
#endif

        // NODIX r141: FG Input "auto" (the release's default) meant Off - nothing was generated until the user picked
        // an input in the menu and restarted, and with no input the RTX 20/30 package was never loaded, so the game's
        // Streamline disabled DLSS-G on RTX 20/30 ("not supported on current hardware") and greyed out its own Frame
        // Generation option. The owner (2026-12-06): "it did not work in Resident Evil Requiem ... nor in Cyberpunk
        // nor in most games", while other OptiScaler builds do. A game that ships Streamline's DLSS-G plugin now gets
        // the DLSSG input by itself: the game's own Frame Generation switch turns NODIX's frame generation on and off.
        // (Volatile: the INI keeps "auto"; an input picked in the menu or the INI always wins.)
        if (!Config::Instance()->FGInput.has_value() &&
            Config::Instance()->FGOutput.value_or_default() == FGOutput::SuperMotion &&
            Config::Instance()->FGEnabled.value_or_default() && !Config::Instance()->SM_Tracking.value_or_default())
        {
            const auto exeDir = Util::ExePath().parent_path();
            std::error_code ec;
            std::optional<std::filesystem::path> slDlssg {};
            if (std::filesystem::is_regular_file(exeDir / L"sl.dlss_g.dll", ec))
                slDlssg = exeDir / L"sl.dlss_g.dll";
            else
                slDlssg = Util::FindFilePath(exeDir, L"sl.dlss_g.dll");

            if (slDlssg.has_value())
            {
                Config::Instance()->FGInput.set_volatile_value(FGInput::DLSSG);
                spdlog::info("NODIX: FG Input auto -> DLSSG via Streamline (the game has {})",
                             wstring_to_string(slDlssg->wstring()));
            }
            else
            {
                spdlog::info("NODIX: FG Input auto -> Off (no Streamline DLSS-G in the game; pick an input in the menu)");
            }
        }

        // Initial state of FG
        State::Instance().activeFgInput = Config::Instance()->FGInput.value_or_default();
        State::Instance().activeFgOutput = Config::Instance()->FGOutput.value_or_default();
        State::Instance().activeFgNvngx = Config::Instance()->FGNvngxReplacement.value_or_default();
        State::Instance().activeFgNvngxCustom = State::Instance().fgNvngxCustom;
        State::Instance().activeFsrFgProvider = Config::Instance()->FSRFGProvider.value_or("");

        // NODIX: DLSS MFG / XeSS on the Tensor Cores in a game with Streamline DLSS-G = the game's OWN DLSS Frame
        // Generation (its real sl.dlss_g, inputs, UI handling and pacing - as the mods that do this well run it),
        // with the NODIX\ package making it run on RTX 20/30. OptiScaler's FG input / output are left out for the
        // session: nothing of Streamline's DLSS-G is hooked or replaced, no Super Motion swapchain is made. Driven
        // through the Super Motion swapchain instead it never matched it (motion vectors, HUD, pacing).
        if (Config::Instance()->NodixNativeDlssgWanted())
        {
            spdlog::info("NODIX: {} runs as the game's own Streamline DLSS Frame Generation (native route)",
                         Config::Instance()->SM_Engine.value_or_default() == 5 ? "XeSS MFG on the Tensor Cores" : "DLSS MFG");
            State::Instance().nodixNativeDlssg = true;
            Config::Instance()->FGInput.set_volatile_value(FGInput::DLSSG);
            State::Instance().activeFgInput = FGInput::NoFG;
            State::Instance().activeFgOutput = FGOutput::NoFG;
        }

        // NODIX: XeSS MFG (Intel's own library) in a game with Streamline DLSS-G inputs = OptiScaler's own XeFG output:
        // its presenter is paced by XeLL (low latency) and it keeps the HUD by the game's HUDless picture. Through the
        // Super Motion presenter every frame was held 65 to 78 ms (two real frames at 27 FPS).
        else if (Config::Instance()->NodixXefgWanted())
        {
            spdlog::info("NODIX: XeSS MFG runs on OptiScaler's XeFG output (XeLL low latency)");
            State::Instance().nodixXefg = true;
            const auto wantedInput = Config::Instance()->FGInput.value_or_default();
            const auto routedInput = (wantedInput == FGInput::NvngxFG) ? FGInput::DLSSG : wantedInput;
            Config::Instance()->FGInput.set_volatile_value(routedInput);
            State::Instance().activeFgInput = routedInput;
            State::Instance().activeFgOutput = FGOutput::XeFG;
        }

        // NODIX r127: FSR MFG in a game with Streamline DLSS-G = DLSS Enabler (dlss-enabler-headless.dll beside
        // OptiScaler) answering the game's DLSS-G through NGX: AMD's FSR 3 frame generation on any GPU, the game's own
        // inputs, HUDless and Streamline pacing. Its anti-ghosting is always on (Nvngx_DllProxy::SetDispatchFlags).
        else if (Config::Instance()->NodixEnablerWanted())
        {
            spdlog::info("NODIX: FSR MFG runs as DLSS Enabler in place of the game's DLSS Frame Generation");
            State::Instance().nodixEnabler = true;
            Config::Instance()->SM_Engine.set_volatile_value(6);
            Config::Instance()->FGInput.set_volatile_value(FGInput::NvngxFG);
            Config::Instance()->FGNvngxReplacement.set_volatile_value(FGNvngxReplacement::Arturs);
            State::Instance().activeFgInput = FGInput::NvngxFG;
            State::Instance().activeFgOutput = FGOutput::NoFG;
            State::Instance().activeFgNvngx = FGNvngxReplacement::Arturs;
        }
        else if (Config::Instance()->NodixFsrFgWanted())
        {
            spdlog::info("NODIX: FSR MFG runs on OptiScaler's FSR FG output for non-DLSSG input");
            State::Instance().activeFgOutput = FGOutput::FSRFG;
        }

        wchar_t hostMode[64] = {};
        if (GetEnvironmentVariableW(L"NODIX_HOST_MODE", hostMode, 64) > 0 && wcscmp(hostMode, L"DX9_X86") == 0)
        {
            spdlog::info("NODIX: Running in DX9 x86 host bridge mode");
            State::Instance().api = API::DX9;
            State::Instance().swapchainInteropApi = SwapchainInteropApi::Dx9wDx12;
            if (State::Instance().activeFgInput == FGInput::NoFG &&
                Config::Instance()->FGOutput.value_or_default() == FGOutput::SuperMotion &&
                Config::Instance()->FGEnabled.value_or_default())
            {
                Config::Instance()->SM_Tracking.set_volatile_value(true);
                State::Instance().activeFgOutput = FGOutput::SuperMotion;
            }
        }

        // NODIX: FG Input "Off" is OptiScaler's plain off. Super Motion tracking the finished picture by itself (no
        // motion vectors, depth or HUDless from the game) runs only when it is picked by name: "SM Tracking". Users
        // who found frame generation working out of the box took that for the full-quality route.
        if (!State::Instance().nodixNativeDlssg && State::Instance().activeFgInput == FGInput::NoFG &&
            State::Instance().activeFgOutput == FGOutput::SuperMotion && !Config::Instance()->SM_Tracking.value_or_default())
        {
            spdlog::info("NODIX: FG Input is Off (SM Tracking not picked), no frame generation");
            State::Instance().activeFgOutput = FGOutput::NoFG;
        }

        // Ensure valid FG configuration
        if (State::Instance().activeFgOutput == FGOutput::NoFG && State::Instance().activeFgInput != FGInput::NoFG &&
            State::Instance().activeFgInput != FGInput::NvngxFG &&
            State::Instance().activeFgInput != FGInput::ForceXeLL)
        {
            spdlog::warn("FG Input {} without an FG Output, using none",
                         magic_enum::enum_name(State::Instance().activeFgInput));
            State::Instance().activeFgInput = FGInput::NoFG;
        }

        if (State::Instance().activeFgInput != FGInput::NvngxFG &&
            State::Instance().activeFgOutput != FGOutput::DLSSG &&
            State::Instance().activeFgOutput != FGOutput::FlipMeter)
        {
            State::Instance().activeFgNvngx = FGNvngxReplacement::None;
        }

        if (State::Instance().activeFgInput == FGInput::NvngxFG)
            State::Instance().activeFgOutput = FGOutput::NoFG;

        // XeFG input to XeFG output runs the game's own XeFG, without OptiScaler's FG pipeline
        if (XeFGInputs::Passthrough())
            State::Instance().activeFgOutput = FGOutput::NoFG;

        // Init Kernel proxies
        NtdllProxy::Init();
        KernelBaseProxy::Init();
        Kernel32Proxy::Init();

        CrashDumps::Init();

        // Check for Wine
        spdlog::info("");
        State::Instance().isRunningOnLinux = IsRunningOnWine();

        // Not foolproof
        // calls LoadLibraryExW inside DllMain but seems mostly fine if we only call NvAPI_GetInterfaceVersionString
        auto isNvidiaViaNvapi = [&]()
        {
            bool nvidiaDetected = false;

            // Only try to load the real nvapi which is located in system32
            auto nvapiModule = NtdllProxy::LoadLibraryExW_Ldr(L"nvapi64.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);

            // No nvapi, should not be nvidia
            if (!nvapiModule)
            {
                spdlog::debug("Nvidia detected: {}", nvidiaDetected);
                return nvidiaDetected;
            }

            if (auto o_NvAPI_QueryInterface =
                    (PFN_NvApi_QueryInterface) KernelBaseProxy::GetProcAddress_()(nvapiModule, "nvapi_QueryInterface"))
            {
                // dxvk-nvapi calls CreateDxgiFactory which we can't do because we are inside DLL_PROCESS_ATTACH
                NvAPI_ShortString desc;
                auto* getVersion = GET_INTERFACE(NvAPI_GetInterfaceVersionString, o_NvAPI_QueryInterface);
                if (getVersion && getVersion(desc) == NVAPI_OK &&
                    (std::string_view(desc) == std::string_view("NVAPI Open Source Interface (DXVK-NVAPI)") ||
                     std::string_view(desc) == std::string_view("DXVK_NVAPI")))
                {
                    spdlog::debug("Using dxvk-nvapi");
                    DISPLAY_DEVICEA dd = {};
                    dd.cb = sizeof(dd);
                    int deviceIndex = 0;

                    while (EnumDisplayDevicesA(nullptr, deviceIndex, &dd, 0))
                    {
                        if (dd.StateFlags & DISPLAY_DEVICE_ACTIVE && std::string_view(dd.DeviceID).contains("VEN_10DE"))
                        {
                            // Having any Nvidia GPU active will take precedence
                            nvidiaDetected = true;
                        }
                        deviceIndex++;
                    }
                }
                else if (o_NvAPI_QueryInterface(0x21382138))
                {
                    spdlog::error("Using fakenvapi as nvapi64.dll, remove it!");
                    nvidiaDetected = false;
                }
                else
                {
                    spdlog::debug("Using Nvidia's nvapi");
                    auto init = GET_INTERFACE(NvAPI_Initialize, o_NvAPI_QueryInterface);
                    if (init && init() == NVAPI_OK)
                    {
                        nvidiaDetected = true;

                        if (auto unload = GET_INTERFACE(NvAPI_Unload, o_NvAPI_QueryInterface))
                            unload();
                    }
                }
            }

            NtdllProxy::FreeLibrary_Ldr(nvapiModule);

            spdlog::debug("Nvidia detected: {}", nvidiaDetected);

            return nvidiaDetected;
        };

        bool possibleNvidia = isNvidiaViaNvapi();
        IdentifyGpu::setNvidiaHint(possibleNvidia);

        if (!possibleNvidia && State::Instance().nodixNativeDlssg)
        {
            spdlog::info(
                "NODIX: Non-NVIDIA GPU detected; routing DLSS MFG selection to AMD FSR FG instead of native DLSS-G");
            State::Instance().nodixNativeDlssg = false;
            Config::Instance()->FGInput.set_volatile_value(FGInput::DLSSG);
            State::Instance().activeFgInput = FGInput::DLSSG;
            State::Instance().activeFgOutput = FGOutput::FSRFG;
        }

        // Quirks can extend the DLL search
        spdlog::info("");
        CheckQuirks(possibleNvidia);

        spdlog::info("");
        spdlog::info("Check for DLSS files");

        auto exePath = Util::ExePath().remove_filename();
        auto optiDllPath = std::filesystem::path(Config::Instance()->MainDllPath.value());

        // Same order as the NGX feature path list
        std::vector<std::filesystem::path> dllFolders;

        if (Config::Instance()->DLSSFeaturePath.has_value())
            dllFolders.push_back(Config::Instance()->DLSSFeaturePath.value());

        // Only the game folder is searched recursively
        auto findDll = [&](const wchar_t* name) -> std::optional<std::filesystem::path>
        {
            for (const auto& folder : dllFolders)
            {
                std::error_code ec;

                if (auto path = folder / name; std::filesystem::is_regular_file(path, ec))
                {
                    LOG_INFO(L"{} found at {}", name, folder.wstring());
                    return path;
                }
            }

            return Util::FindFilePath(exePath, name);
        };

        if (Config::Instance()->NVNGX_DLSS_Library.has_value())
        {
            std::filesystem::path dlssPath(Config::Instance()->NVNGX_DLSS_Library.value());
            std::error_code ec;

            // Accepts the dll or its folder
            if (std::filesystem::is_directory(dlssPath, ec))
                dlssPath /= L"nvngx_dlss.dll";

            if (std::filesystem::is_regular_file(dlssPath, ec))
            {
                Config::Instance()->NVNGX_DLSS_Library.set_volatile_value(dlssPath.wstring());
                State::Instance().NVNGX_DLSS_Path = dlssPath.wstring();
                dllFolders.push_back(dlssPath.parent_path());
                LOG_INFO("nvngx_dlss.dll override found at {}", wstring_to_string(dlssPath.wstring()));
            }
            else
            {
                LOG_WARN("nvngx_dlss.dll override not found at {}, ignoring it", wstring_to_string(dlssPath.wstring()));
                Config::Instance()->NVNGX_DLSS_Library.reset_volatile();
            }
        }

        dllFolders.push_back(optiDllPath);
        // NODIX r138k: OptiScaler.dll's own folder too. NODIX_Host64 runs from the game's NODIX\ folder, so the game's
        // folder (where OptiScaler.dll and the game's nvngx_dlss.dll are) was searched by neither of the above.
        if (auto ownFolder = Util::DllPath().parent_path(); ownFolder != optiDllPath)
            dllFolders.push_back(ownFolder);

        if (!State::Instance().NVNGX_DLSS_Path.has_value())
            State::Instance().NVNGX_DLSS_Path = findDll(L"nvngx_dlss.dll");

        State::Instance().NVNGX_DLSSD_Path = findDll(L"nvngx_dlssd.dll");
        State::Instance().NVNGX_DLSSG_Path = findDll(L"nvngx_dlssg.dll");

        // Not 100% accurate for Nvidia cards without DLSS
        if (Config::Instance()->DLSSEnabled.value_or_default() && possibleNvidia)
        {
            if (State::Instance().NVNGX_DLSS_Path.has_value())
            {
                spdlog::info("Enabling DLSS");
                Config::Instance()->DLSSEnabled.set_volatile_value(true);
            }
            else
            {
                spdlog::warn("nvngx_dlss.dll not found, disabling DLSS");
                Config::Instance()->DLSSEnabled.set_volatile_value(false);
            }

            // Assumes that dxgi spoofing is only used to enable DLSS
            if (!Config::Instance()->DxgiSpoofing.has_value())
            {
                spdlog::info("Disabling DxgiSpoofing");
                Config::Instance()->DxgiSpoofing.set_volatile_value(false);
            }
        }
        else
        {
            Config::Instance()->DLSSEnabled.set_volatile_value(false);
        }

        // NODIX Super Motion: the RTX 20/30 frame generation package (its proxy, dlssg_sm86.ini and dlssg_sm86\, all in
        // the NODIX\ folder beside OptiScaler - nothing of it next to dxgi.dll). It has to be in the process before
        // anything loads NVIDIA's NGX core (OptiScaler itself below, the game's Streamline): it takes the core over as
        // that loads. A copy the game already loaded as its own version.dll is left as it is.
        const int bootSmEngine = Config::Instance()->SM_Engine.value_or_default();
        // NODIX r134: and where Super Motion is switched on later, on its own motion - a 64-bit DX9 game (OptiScaler as
        // d3d9.dll: D3D9_Hooks turns Super Motion and SM Tracking on when the game makes its device, after this point)
        // or SM Tracking picked by name. Outlast: the package was never loaded, DLSS MFG said "RTX 20/30 need the
        // compatibility package" and nothing was made.
        bool smLater = false;
        if (Config::Instance()->FGOutput.value_or_default() == FGOutput::SuperMotion &&
            Config::Instance()->FGEnabled.value_or_default())
        {
            wchar_t selfName[MAX_PATH] = {};
            GetModuleFileNameW(hModule, selfName, MAX_PATH);
            const bool asD3d9 = _wcsicmp(std::filesystem::path(selfName).filename().c_str(), L"d3d9.dll") == 0;
            smLater = asD3d9 || Config::Instance()->SM_Tracking.value_or_default();
        }
        const bool wantsNodixNvPackage =
            possibleNvidia &&
            (State::Instance().nodixNativeDlssg ||
             ((State::Instance().activeFgOutput == FGOutput::SuperMotion || smLater) &&
              (bootSmEngine == 4 || (bootSmEngine == 5 && Config::Instance()->SM_XessTensor.value_or_default()))));
        if (wantsNodixNvPackage)
        {
            // The folder dxgi.dll / OptiScaler.dll itself is in (MainDllPath can be its OptiScaler\ subfolder)
            wchar_t selfPath[MAX_PATH] = {};
            GetModuleFileNameW(hModule, selfPath, MAX_PATH);
            const auto nodixProxy = std::filesystem::path(selfPath).parent_path() / L"NODIX" / L"version.dll";

            if (std::filesystem::exists(nodixProxy))
            {
                // Which model the package runs is read from its INI as it loads: DLSS-G's own, or Intel's XeSS-FG on
                // the Tensor Cores - as picked in the menu. (Up to 5 generated frames: 6X.)
                {
                    const auto nodixIni = nodixProxy.parent_path() / L"dlssg_sm86.ini";
                    const bool xess = Config::Instance()->SM_Engine.value_or_default() == 5 &&
                                      Config::Instance()->SM_XessTensor.value_or_default();
                    WritePrivateProfileStringW(L"FrameGeneration", L"Engine", xess ? L"XeSS" : L"DLSS", nodixIni.c_str());
                    WritePrivateProfileStringW(L"FrameGeneration", L"MaxGeneratedFrames", xess ? L"3" : L"5", nodixIni.c_str());

                    // NODIX r140: the menu's DLSS-G preset reaches the package (it runs what its INI says, whatever a
                    // driver profile asks): Default / A = full, B = UI recomposition, C = FG Lite - 32 to 54% less GPU
                    // time per generated frame (the package's own figures), so more real frames at 5X / 6X.
                    if (!xess)
                    {
                        const int preset = Config::Instance()->SM_DlssgPreset.value_or_default();
                        const wchar_t* letter = preset == 2 ? L"B" : preset == 3 ? L"C" : L"A";
                        WritePrivateProfileStringW(L"DLSSG", L"Preset", letter, nodixIni.c_str());
                        spdlog::info("NODIX: RTX 20/30 package DLSS-G preset {}", wstring_to_string(letter));
                    }
                }

                HMODULE nodix = LoadLibraryExW(nodixProxy.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
                spdlog::info("NODIX: RTX 20/30 frame generation package {} ({})",
                             nodix != nullptr ? "loaded" : "failed to load", wstring_to_string(nodixProxy.wstring()));
            }
            else
            {
                spdlog::info("NODIX: no RTX 20/30 frame generation package at {}", wstring_to_string(nodixProxy.wstring()));
            }
        }

        // NODIX: Auto-load XeFGUnlock.asi BEFORE CheckMemoryForProxies() / XeFGProxy::InitXeFG()
        // so LdrRegisterDllNotification catches libxess_fg.dll on load with ExtraPacing=true for XeFG_Dx12.
        if (WantsXeFGUnlocker())
        {
            wchar_t selfPath[MAX_PATH] = {};
            GetModuleFileNameW(hModule, selfPath, MAX_PATH);
            const auto baseDir = std::filesystem::path(selfPath).parent_path();
            const std::filesystem::path candidates[] = {
                baseDir / L"plugins" / L"XeFGUnlock.asi",
                std::filesystem::path(Config::Instance()->MainDllPath.value()) / L"plugins" / L"XeFGUnlock.asi",
                baseDir / L"xess" / L"XeFGUnlock.asi",
                std::filesystem::path(Config::Instance()->MainDllPath.value()) / L"xess" / L"XeFGUnlock.asi",
            };
            for (const auto& cand : candidates)
            {
                std::error_code ec;
                if (std::filesystem::is_regular_file(cand, ec))
                {
                    if (KernelBaseProxy::GetModuleHandleW_()(L"XeFGUnlock.asi") == nullptr)
                    {
                        const auto iniPath = cand.parent_path() / L"XeFGUnlock.ini";
                        if (std::filesystem::is_regular_file(iniPath, ec) &&
                            (State::Instance().nodixXefg || State::Instance().activeFgOutput == FGOutput::XeFG))
                        {
                            WritePrivateProfileStringW(L"XeFG", L"ExtraPacing", L"true", iniPath.c_str());
                        }

                        if (HMODULE hUnlocker = LoadLibraryExW(cand.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH))
                        {
                            _asiHandles.push_back(hUnlocker);
                            RegisterLoadedAsi(cand);
                            if (auto init = (PFN_InitializeASI) KernelBaseProxy::GetProcAddress_()(hUnlocker, "InitializeASI"))
                                init();
                            PluginApi::InitPlugin(
                                hUnlocker,
                                (PFN_OptiPluginInit) KernelBaseProxy::GetProcAddress_()(hUnlocker, OPTI_PLUGIN_INIT_NAME),
                                cand);
                            spdlog::info("NODIX: Loaded XeFG 6X unlocker from {}", wstring_to_string(cand.wstring()));
                        }
                    }
                    break;
                }
            }
        }

        // Check for working mode and attach hooks
        spdlog::info("");
        CheckWorkingMode();
        CheckMemoryForProxies();

        // OptiFG & Overlay Checks
        if ((Config::Instance()->FGInput.value_or_default() == FGInput::Upscaler) &&
            !Config::Instance()->DisableOverlays.has_value())
            Config::Instance()->DisableOverlays.set_volatile_value(true);

        if (Config::Instance()->DisableOverlays.value_or_default())
        {
            _wputenv_s(L"SteamNoOverlayUIDrawing", L"1");
            SetEnvironmentVariableW(L"SteamNoOverlayUIDrawing", L"1");
        }

        // FSR4 Watermark, overrides environment variable only if set in config
        // The driver only checks whether the variable exists so disabling has to remove it
        if (Config::Instance()->Fsr4EnableWatermark.has_value())
        {
            Util::SetFlagEnvVar(L"MLSR-WATERMARK", Config::Instance()->Fsr4EnableWatermark.value());

            if (Config::Instance()->Fsr4EnableWatermark.value() && !Config::Instance()->FpsOverlayPosition.has_value())
                Config::Instance()->FpsOverlayPosition.set_volatile_value(FpsOverlayPos_TopRight);
        }

        if (Config::Instance()->FSRFGEnableWatermark.has_value())
        {
            Util::SetFlagEnvVar(L"MLFI-WATERMARK", Config::Instance()->FSRFGEnableWatermark.value());

            if (Config::Instance()->FSRFGEnableWatermark.value() && !Config::Instance()->FpsOverlayPosition.has_value())
                Config::Instance()->FpsOverlayPosition.set_volatile_value(FpsOverlayPos_TopRight);
        }

        // Asi plugins stay in DllMain, some expect to run before other dlls and the exe's TLS callbacks
        if (Config::Instance()->LoadAsiPlugins.value_or_default())
        {
            spdlog::info("");
            LoadAsiPlugins();
        }

        if (!Config::Instance()->DxgiSpoofing.has_value() && !State::Instance().nvngxReplacement.has_value())
        {
            LOG_WARN("Nvngx replacement not found!");

            if (!State::Instance().nvngxExists)
            {
                LOG_WARN("nvngx.dll not found! - disabling spoofing");
                Config::Instance()->DxgiSpoofing.set_volatile_value(false);
            }
        }

        if (Config::Instance()->EnableFsr2Inputs.value_or_default())
        {
            spdlog::info("");

            if (Config::Instance()->UseFsr2VulkanInputs.value_or_default())
                HookFSR2VkExeInputs();
            else if (Config::Instance()->UseFsr2Dx11Inputs.value_or_default())
                HookFSR2Dx11ExeInputs();
            else
            {
                handle = GetDllNameWModule(&fsr2NamesW);
                if (handle != nullptr)
                    HookFSR2Inputs(handle);

                handle = GetDllNameWModule(&fsr2BENamesW);
                if (handle != nullptr)
                    HookFSR2Dx12Inputs(handle);

                HookFSR2ExeInputs();
            }
        }

        if (Config::Instance()->EnableFsr3Inputs.value_or_default())
        {
            handle = GetDllNameWModule(&fsr3NamesW);
            if (handle != nullptr)
                HookFSR3Inputs(handle);

            handle = GetDllNameWModule(&fsr3BENamesW);
            if (handle != nullptr)
                HookFSR3Dx12Inputs(handle);

            HookFSR3ExeInputs();
        }
        // HookFfxExeInputs();

        if (State::Instance().activeFgInput == FGInput::FSRFG30)
        {
            FSR3FG::HookFSR3FGInputs();
            FSR3FG::HookFSR3FGExeInputs();
        }

        if (State::Instance().activeFgInput == FGInput::Upscaler &&
            State::Instance().gameEngine == GameEngineType::Unity && !Config::Instance()->FGResourceFlip.has_value())
        {
            LOG_WARN("Unity detected with Upscaler input, but FGResourceFlip is not set. Enabling it");
            Config::Instance()->FGResourceFlip.set_volatile_value(true);
        }

        for (size_t i = 0; i < 300; i++)
        {
            State::Instance().frameTimes.push_back(0.0f);
            State::Instance().upscaleTimes.push_back(0.0f);
        }

        spdlog::info("");
        spdlog::info("Init done");
        spdlog::info("---------------------------------------------");
        spdlog::info("");

        if (o_ExeEntry == nullptr)
            CreateThread(nullptr, 0, getGpuInfo, GetDllNameWModule(&dx12NamesW), 0, nullptr);

#ifndef _DEBUG
        if (Config::Instance()->LogLevel.value_or_default() == 0 && Config::Instance()->LogToFile.value_or_default())
        {
            std::thread(
                []()
                {
                    std::this_thread::sleep_for(std::chrono::minutes(10));

                    // If still logging after 10 minutes, send notification
                    if (Config::Instance()->LogLevel.value_or_default() == 0 &&
                        Config::Instance()->LogToFile.value_or_default())
                    {
                        ImGuiToast notification({ ImGuiToastType::Warning, 30000,
                                                  "That's likely unintended and will lead to big OptiScaler.log\n"
                                                  "Please disable logging to file and delete OptiScaler.log" });

                        notification.setTitle("Trace logging still active");

                        ImGui::InsertNotification(notification);
                    }
                })
                .detach();
        }
#endif

        break;
    }

    case DLL_PROCESS_DETACH:
        State::Instance().isShuttingDown = true;

        // Unhooking and cleaning stuff causing issues during shutdown.
        // Disabled for now to check if it cause any issues
        // UnhookApis();
        // unhookStreamline();
        // unhookGdi32();
        // unhookWintrust();
        // unhookCrypt32();
        // unhookAdvapi32();
        // DetachHooks();

        if (skModule != nullptr)
            NtdllProxy::FreeLibrary_Ldr(skModule);

        if (reshadeModule != nullptr)
            NtdllProxy::FreeLibrary_Ldr(reshadeModule);

        if (_asiHandles.size() > 0)
        {
            for (size_t i = 0; i < _asiHandles.size(); i++)
                NtdllProxy::FreeLibrary_Ldr(_asiHandles[i]);
        }

        for (const PVOID& v : State::Instance().modulesToFree)
        {
            NtdllProxy::FreeLibrary_Ldr(v);
        }

        spdlog::info("");
        spdlog::info("DLL_PROCESS_DETACH");
        spdlog::info("Unloading OptiScaler");
        CloseLogger();

        break;

    case DLL_THREAD_ATTACH:
        // LOG_DEBUG_ONLY("DLL_THREAD_ATTACH from module: {0:X}, count: {1}", (UINT64)hModule, loadCount);
        break;

    case DLL_THREAD_DETACH:
        // LOG_DEBUG_ONLY("DLL_THREAD_DETACH from module: {0:X}, count: {1}", (UINT64)hModule, loadCount);
        break;

    default:
        LOG_WARN("Call reason: {0:X}", ul_reason_for_call);
        break;
    }

    return TRUE;
}
