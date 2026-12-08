# Third-party code

NODIX OptiScaler is GPL-3.0 (see [LICENSE](LICENSE)). The code below is not NODIX's; each keeps its
own license, which is in its files or folder. When in doubt, the notice in the file is what applies.

## Included in this repository (as upstream OptiScaler includes it)

| Where | What | Owner | License |
|---|---|---|---|
| `OptiScaler/include/fsr2`, `fsr2_212`, `fsr3`, `fsr31`, `OptiScaler/library/fsr*`, `shaders/output_scaling/fsr1` | FidelityFX FSR headers, libraries and shaders | AMD | MIT |
| `OptiScaler/include/device_info` | device_info | AMD | MIT |
| `external/AntiLag2-SDK` | Anti-Lag 2 SDK | AMD | MIT |
| `OptiScaler/include/detours`, `OptiScaler/library/detours` | Detours | Microsoft | MIT |
| `OptiScaler/include/d3dx`, `OptiScaler/library/d3dx` | D3DX11 | Microsoft | its own license |
| `external/directx_agility_sdk` | DirectX Agility SDK headers | Microsoft | `LICENSE.txt` there |
| `OptiScaler/shaders/shader_tools` | DXC / FXC shader compilers | Microsoft | its own license |
| `OptiScaler/include/ort` | ONNX Runtime and DirectML API headers | Microsoft | MIT |
| `OptiScaler/library/vulkan` | Vulkan loader import library | Khronos Group | Apache-2.0 |
| `OptiScaler/include/imgui` | Dear ImGui | Omar Cornut and contributors | MIT |
| `external/freetype` | FreeType | The FreeType Project | FTL or GPL-2.0 |
| `external/nlohmann` | JSON for Modern C++ | Niels Lohmann | MIT |
| `external/latencyflex` | LatencyFleX header | Tatsuyuki Ishi | Apache-2.0 |
| `OptiScaler/include/flag-set-cpp` | flag-set-cpp | its author | MIT |
| `OptiScaler/include/sha1` | SHA-1 | its author | Public domain |

## Not included - fetched by `get-dependencies.ps1`

Listed file by file, with repository and commit, in `dependencies.json`.

| What | Owner | From |
|---|---|---|
| DLSS SDK headers (NGX), 310.7.0 | NVIDIA | github.com/NVIDIA/DLSS |
| Streamline, `sl.param`, the NGX headers upstream keeps | NVIDIA | upstream OptiScaler's tree, at its commit |
| NVAPI | NVIDIA | github.com/NVIDIA/nvapi (submodule) |
| Optical Flow SDK 5.0 interface headers | NVIDIA (MIT headers) | github.com/mbucchia/Optical-Flow-SDK |
| XeSS SDK | Intel | github.com/intel/xess (submodule) |
| FidelityFX SDK (v1 and v2) | AMD | GPUOpen (submodules) |
| Vulkan headers, spdlog, simpleini, magic_enum, unordered_dense | their authors | submodules |
| DLSS NR code and shaders | Dagherbou, wilsjo2 and contributors (GPL-3.0) | github.com/wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass |
| Peripheral Warp | Yuri Grib (BeliyG3) (MIT) | the same DLSS NR fork |

The DLSS NR shaders also carry colour processing derived from RenoDX by clshortfuse (MIT); its
attribution and license come with the fork's files.

## Code NODIX wrote on others' work

- `OptiScaler/framegen/supermotion/lf_dlssg_ada.h` - the Ada MFG adaptation, based on `MfgUnlock.cpp`
  in wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass, adapted there from y4my4my4m/OptiScaler_DLSSNR_Multipass_MFG
  (GPL-3.0).
- `patches/dlssnr-nodix.patch` - NODIX's changes to four files of the DLSS NR fork (GPL-3.0).
- Everything else outside the folders above is upstream OptiScaler (GPL-3.0) or NODIX's own (GPL-3.0).
