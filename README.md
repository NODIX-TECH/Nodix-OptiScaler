# NODIX OptiScaler

NODIX OptiScaler is a fork of [OptiScaler](https://github.com/optiscaler/OptiScaler) by NODIX TECH.
On top of OptiScaler it adds:

- **SuperMotion** - NODIX's own frame generation (`OptiScaler/framegen/supermotion`), with its
  pacing, latency and capture paths;
- **32-bit games** - the bridges that let 32-bit DX9 / DXGI games use OptiScaler through a 64-bit
  host (`NODIX_Bridge`);
- **DLSS NR** (neural rendering) integration, built on the DLSS NR forks credited below;
- the **NODIX OptiScaler installer** app (`Installer`).

Official releases: **https://github.com/NODIX-TECH/Nodix-OptiScaler** - the only official place to
download NODIX OptiScaler.

## What is in this repository

| Folder | What |
|---|---|
| `OptiScaler/` | The OptiScaler DLL: upstream OptiScaler plus NODIX's changes and additions. |
| `NODIX_Bridge/` | The 32-bit DXGI and D3D9 bridges and the 64-bit host (`NODIX_Host64.exe`). |
| `Installer/` | The NODIX OptiScaler installer (F#, .NET 8, Avalonia). See [Installer/README.md](Installer/README.md). |
| `external/` | Third-party code upstream OptiScaler keeps in its tree; the rest is fetched (below). |
| `patches/` | NODIX's changes to files of the DLSS NR fork, which are not published here. |
| `dependencies.json` | Every file this repository does not carry, with its repository, pinned commit and path. |
| `docs/` | Upstream OptiScaler's README; `Config.md`, `Features.md`... are upstream's documents. |

## What is not in this repository, and how to get it

NVIDIA's files and code written by other modders are **not** published here. They are needed to
build, so `get-dependencies.ps1` puts them back - each one from its own public repository at the
exact commit NODIX builds with:

- NVIDIA DLSS SDK headers (NGX) - [NVIDIA/DLSS](https://github.com/NVIDIA/DLSS), DLSS SDK 310.7.0;
- NVIDIA Streamline and `sl.param` - as upstream OptiScaler keeps them;
- NVIDIA Optical Flow SDK 5.0 interface headers - [mbucchia/Optical-Flow-SDK](https://github.com/mbucchia/Optical-Flow-SDK) (MIT);
- NVAPI and the other submodules of upstream OptiScaler, at upstream's pins;
- the DLSS NR code - [wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass](https://github.com/wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass)
  (GPL-3.0), with NODIX's changes from `patches/dlssnr-nodix.patch`;
- Peripheral Warp - by Yuri Grib (BeliyG3), MIT, as the DLSS NR fork carries it.

No NVIDIA runtime (DLLs) is part of any of this: the NVIDIA driver installs what OptiScaler loads.

## Building

1. Install **Visual Studio 2022** with *Desktop development with C++* (toolset v143, Windows 10/11
   SDK) and **Git for Windows**.
2. Fetch the dependencies:
   ```powershell
   powershell -ExecutionPolicy Bypass -File get-dependencies.ps1
   ```
3. Open `OptiScaler.sln` and build **Release | x64**. The result is `OptiScaler.dll`; rename it to a
   proxy name (`dxgi.dll`, `winmm.dll`, `version.dll`...) beside a game, as OptiScaler's own
   `setup_windows.bat` does.
4. The 32-bit bridges and the host: build `NODIX_Bridge/dxgi_x86`, `NODIX_Bridge/d3d9_x86` (Win32) and
   `NODIX_Bridge/host64` (x64) from their `.vcxproj` files.

The release version that goes into the DLLs' details is `OptiScaler/nodix_version.h`.

## License

NODIX OptiScaler is free software under the **GNU General Public License v3.0** - see [LICENSE](LICENSE),
the same license as OptiScaler. Third-party code keeps its own license: see [THIRD_PARTY.md](THIRD_PARTY.md).

The NODIX name and logo identify NODIX TECH's releases. A fork is welcome under the GPL; please give it
its own name, so users can tell it from the official NODIX OptiScaler.

## Credits

- **OptiScaler** - cdozdil, nitec and all OptiScaler contributors; OptiScaler began as
  [CyberFSR2](https://github.com/PotatoOfDoom/CyberFSR2) by PotatoOfDoom.
- **DLSS NR** - [Dagherbou/OptiScaler_DLSSNR](https://github.com/Dagherbou/OptiScaler_DLSSNR) and
  [wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass](https://github.com/wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass);
  the Ada multi-frame-generation adaptation in `lf_dlssg_ada.h` comes from wilsjo2's fork, adapted
  there from y4my4my4m/OptiScaler_DLSSNR_Multipass_MFG.
- **RenoDX** by clshortfuse (MIT) - colour processing in the DLSS NR shaders.
- **Peripheral Warp** by Yuri Grib (BeliyG3) (MIT) - used by the DLSS NR spatial shaders.
- **dlssg_compat** by sdli1995 - its DLLs ship in the NODIX releases as its author publishes them and
  SuperMotion loads them at run time; its code is not part of this repository.

To support the original OptiScaler developers: [cdozdil on GitHub Sponsors](https://github.com/sponsors/cdozdil)
and [nitec on Buy Me a Coffee](https://buymeacoffee.com/nitec).
