# VStream-NTC (DCS World)

[![License: MIT](https://img.shields.io/badge/License-MIT-green.svg)](LICENSE)

[中文](README.md) | **English**

> **Edition Notice**: The current `dcs` branch is tailored for **DCS World**. For **Microsoft Flight Simulator 2020**, switch to the [`main`](https://github.com/CangGuY/VStream-NTC/tree/main) branch and download the [`v0.1.0 (MSFS 2020)`](https://github.com/CangGuY/VStream-NTC/releases/tag/v0.1.0) Release (do not mix binaries between the two editions).
>
> | Edition | Branch | Release | Notes |
> | --- | --- | --- | --- |
> | **MSFS 2020** | [`main`](https://github.com/CangGuY/VStream-NTC/tree/main) | [`v0.1.0 (MSFS 2020)`](https://github.com/CangGuY/VStream-NTC/releases/tag/v0.1.0) | For Microsoft Flight Simulator 2020 (general DX11 edition) |
> | **DCS World (Current)** | `dcs` | [`v0.1.0-dcs (DCS World)`](https://github.com/CangGuY/VStream-NTC/releases/tag/v0.1.0-dcs) | For DCS World (MT & ST, with helper-process bypass, ZIP offline packer, etc.) |

Zero-overhead Direct3D 11 (`d3d11.dll`) proxy-layer VRAM virtualization and offline `.ntcpak` asset packer tailored for **DCS World** (MT `bin-mt\` & ST `bin\`), ported from VStream-NTC to cut dedicated VRAM usage (typically ~35–60% depending on GPU, scene, and settings) on 4–8 GB GPUs without modifying game files.

---

## DCS-Specific Port Highlights

- **Helper-Process Transparent Bypass (`src/entry/process_filter.h`)**
  - DCS World places `edCefRenderProcess.exe`, `edCefCrashpadProcess.exe`, `DCS_updater.exe`, `edm_tool.exe`, `luae.exe`, and `dcs_launcher.exe` alongside `DCS.exe` in `bin\`. These helper processes pass straight through to `System32\d3d11.dll` without opening `VStream-NTC.log` or arming VEH/UEF.
  - Optional `VSTC_ALLOW_PROCESS` environment variable (comma- or semicolon-separated process basenames) restricts activation before INI/log initialization.
- **In-Process Auxiliary Caller Filter**
  - Prevents embedded Chromium/CEF (`libcef.dll`, `edWebviewBrowser.dll`, `lua-gui_webview.dll`) and media/ANGLE callers from claiming the primary `VSTCCore` device slot from `dx11backend.dll`.
- **DCS DXGI SwapChain & DLSS / NVAPI / VR Compatibility**
  - COM-identity matching (`IsSameComObject`) in `IDXGIFactory::CreateSwapChain` and `IDXGIFactory2::CreateSwapChainForHwnd` handles DCS passing `IDXGIDevice*` directly.
  - Hooks both `IDXGISwapChain::Present` and `IDXGISwapChain1::Present1` even after `QueryInterface(IDXGISwapChain1..4)`.
  - Forwards `ID3D10Multithread`, `ID3DUserDefinedAnnotation`, `ID3D11VideoDevice`/`Context`, and private NVIDIA/NGX/NVAPI/OpenVR IIDs in `DeviceProxy` / `ContextProxy` / `SwapChainProxy` so **DLSS (`nvngx_dlss.dll`)**, **Reflex**, and **VR** work seamlessly.
- **Rectangular Aircraft/Cockpit Texture Gate**
  - Manages textures with `Width >= 512`, `Height >= 512`, and `max(Width, Height) >= 1024` (covering DCS `4096x1024`, `2048x1024`, `2048x512`, `1024x512` liveries and cockpit panels while skipping small UI/icons), and raises `kMaxSingleMipSliceBytes` to `128 MB`.
- **Native DCS `.zip` + Loose `.dds` Offline Packer (`vstc_packer.exe`, `src/pak/zip_reader.cpp`)**
  - Zero-dependency ZIP32/ZIP64 + early-stop RFC-1951 Deflate reader scans DCS texture archives (`Bazar`, `CoreMods`, `Mods`, and `Saved Games\DCS\Liveries`) directly without unpacking ~160 GB of `.zip` files, gracefully skipping protected/encrypted archives.
- **Low-RAM `.ntcpak` Reading & Terrain Standby Cache Purge**
  - `pak_mmap` defaults to `false` in DCS: keeps only the compact index (~1.4 MB) in RAM and uses positional `ReadFile` instead of `MapViewOfFile`.
  - `purge_terrain_cache` defaults to `true` in DCS: at init, opens and closes `Mods\terrains\*\(surface|Map|Scenes)\*.{surface5,sup5,ng5,scn5}` with `FILE_FLAG_NO_BUFFERING` to purge Windows standby RAM cache for DCS terrain files.
  - Relative paths (`pak`, `dump_dir`, `libntc`) are resolved relative to the `d3d11.dll` directory so `pak = ..\bin\vstream_assets.ntcpak` works reliably in `bin-mt\`.

---

## Installation in DCS World

> Requires **Microsoft Visual C++ 2015–2022 Redistributable (x64)**.

1. Copy `d3d11.dll`, `vstc_packer.exe`, and `VStream-NTC.ini` (copied and renamed from `VStream-NTC.ini.example`) into **`<DCS World>\bin\`** and **`<DCS World>\bin-mt\`**.
2. In `<DCS World>\bin-mt\VStream-NTC.ini`, set `pak = ..\bin\vstream_assets.ntcpak` so both `bin` and `bin-mt` share one `.ntcpak`.
3. **(Recommended, optional)** Build an offline `.ntcpak` to replace the runtime RAM LZ4 cache with disk-backed compressed Mip 0:
   - **Aircraft + Cockpits + Liveries only (fast, smaller pak)**:
     ```powershell
     & "<DCS World>\bin\vstc_packer.exe" --dcs --dcs-scope aircraft --codec hybrid
     ```
   - **Full DCS (Aircraft + Terrains + Core + Liveries)**:
     ```powershell
     & "<DCS World>\bin\vstc_packer.exe" --dcs --dcs-scope all --codec hybrid
     ```
   - When `--out` is omitted, `--dcs` writes to `<DCS World>\bin\vstream_assets.ntcpak` by default.
   - Additional options: `--dcs-dir <path>`, `--dcs-scope aircraft|terrains|liveries|core|all`, `--in <extra_dir>` (repeatable), `--no-zip`, `--codec neural|lz4|hybrid`, `--min-hits <N>`, `--threads <N>`, `--ntc-dir <dir>`, `--limit <N>`, `--verify <pak>`.
4. Runtime logs are written to `VStream-NTC.log` in the same directory; press `F9` in-game to toggle texture dumping (disabled by default).

### Uninstall / Disable

Remove `d3d11.dll` (and optionally `VStream-NTC.ini`, `VStream-NTC.log`, `vstream_assets.ntcpak`) from `<DCS World>\bin\` and `<DCS World>\bin-mt\`. No game files are ever altered.

---

## Configuration Reference (`VStream-NTC.ini` / Environment Variables)

`VSTC_*` environment variables take precedence over `VStream-NTC.ini` (INI keys may also omit the `vstc_` prefix):

| INI Key | Environment Variable | Default | Description |
| --- | --- | --- | --- |
| `backend` | `VSTC_BACKEND` | `auto` | `auto` / `nodx12` / `dx12` (code default `auto -> nodx12`; `VStream-NTC.ini.example` sets `nodx12`) |
| `gpu_backend` | `VSTC_GPU_BACKEND` | `true` | Allow GPU backend initialization |
| `pak` / `pak_path` | `VSTC_PAK` | `vstream_assets.ntcpak` | `.ntcpak` cold archive path (relative paths resolve against `d3d11.dll` directory) |
| `pak_mmap` | `VSTC_PAK_MMAP` | `false` | Whether to `MapViewOfFile` `.ntcpak` (DCS defaults to `false`: in-RAM index + positional `ReadFile`) |
| `purge_terrain_cache` | `VSTC_PURGE_TERRAIN_CACHE` | `true` | Purge Windows standby RAM cache for DCS terrain `.surface5`/`.sup5`/`.ng5`/`.scn5` files at init |
| `libntc` | `VSTC_LIBNTC` | `libntc.dll` | Optional external `libntc.dll` path |
| `channel` | `VSTC_CHANNEL` | `auto` | Writeback channel: `auto` / `a` / `b` |
| `codec` | `VSTC_CODEC` | `auto` | Preferred cold archive decoder: `auto` / `neural` / `lz4` |
| `frame_budget_mb` | `VSTC_FRAME_BUDGET_MB` | `16` | Max per-frame GPU upload budget for promotions (`1–64` MB) |
| `gpu_budget_ms` | `VSTC_GPU_BUDGET_MS` | `2.5` | Per-frame upload TDR duration threshold (ms) |
| `manage_mip1` | `VSTC_MANAGE_MIP1` | `true` | Manage oversized static `MipLevels=1` texture downsampling |
| `mip1_min_dim` | `VSTC_MIP1_MIN_DIM` | `2048` | Minimum edge threshold for `mip1` management (`1024–8192`) |
| `max_promote_dim` | `VSTC_MAX_PROMOTE_DIM` | `4096` | Max texture dimension allowed to promote to full-res (`1024–16384`) |
| `lz4_ram_max_mb` | `VSTC_LZ4_RAM_MAX_MB` | `2048` | Runtime system-RAM LZ4 cache limit (minimum `64` MB) |
| `dump` | `VSTC_DUMP` | `false` | Enable texture dumping on startup |
| `dump_dir` | `VSTC_DUMP_DIR` | `<dll_dir>\vstc_dump` | Texture dump output directory |
| `dump_max_mb` | `VSTC_DUMP_MAX_MB` | `2048` | Texture dump disk quota (MB) |
| *(Env only)* | `VSTC_ALLOW_PROCESS` | empty | Comma/semicolon-separated process basename allow-list evaluated before INI/log init |

---

## Build (Windows x64, MSVC + Ninja + vcpkg)

Requires vcpkg packages (`lz4`, `minhook`, `xxhash`) for triplet `x64-windows-static-md` (CMake also supports `FetchContent` fallback if vcpkg packages are not found).

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release `
  -DCMAKE_TOOLCHAIN_FILE=C:/vcpkg/scripts/buildsystems/vcpkg.cmake `
  -DVCPKG_TARGET_TRIPLET=x64-windows-static-md
cmake --build build --clean-first
```

Builds with `/W4 /WX` (zero warnings) and produces:
- `build\d3d11.dll` (and `build\test_bin\d3d11.dll`) — DX11 proxy DLL
- `build\vstc_packer.exe` — Offline DCS `.zip`/`.dds` → `.ntcpak` builder
- `build\test_bin\vstc_unit_test.exe` — Unit tests (LRU hysteresis, BC2/BC4, process filter, ZIP/Deflate)
- `build\test_bin\vstc_smoke_test.exe` — End-to-end GPU smoke tests under D3D11 Debug Layer
- `build\test_bin\vstc_bench.exe` — Codec and streaming benchmark

---

## AI Usage Disclosure

To maintain full transparency regarding documentation, research, and publishing:

- **Documentation Generation**: Project documentation (including `README.md`, `README_EN.md`, and related usage/configuration guides) was generated and organized with AI assistance.
- **Technical Reference Research**: AI was used during development and research to look up, cross-check, and summarize relevant technical documentation and API specifications.
- **Packaging & Publishing**: Archive packaging, open-source license setup, and uploading/publishing to the GitHub repository and Release were also carried out with AI assistance.
- If any discrepancy exists between the documentation and actual runtime behavior, please refer to the source code in this repository; Issues and Pull Requests are welcome.

---

## Acknowledgements

Special thanks to **Google Antigravity** and **Gemini 4 Neon (基米氖)** for their invaluable assistance with project documentation, technical reference research, archive packaging, and open-source publishing.

---

## License & Third-Party Components

### License

This project is released under the **[MIT License](LICENSE)**. You are free to use, copy, modify, merge, publish, distribute, sublicense, and use this project **commercially**, provided that the original copyright notice and permission notice (**attribution**) are included in all copies or substantial portions of the software. The software is provided "AS IS", without warranty of any kind.

### Third-Party Components

- Built with and linked against the following open-source libraries (resolved via `vcpkg` or CMake `FetchContent`):
  - [MinHook](https://github.com/TsudaKageyu/minhook)
  - [LZ4](https://github.com/lz4/lz4)
  - [xxHash](https://github.com/Cyan4973/xxHash)
- Optional extension interfaces follow the [NVIDIA-RTX/RTXNTC](https://github.com/NVIDIA-RTX/RTXNTC) interface conventions (NVIDIA SDK files are not bundled in this repository).
