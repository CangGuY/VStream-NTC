# VStream-NTC

[![License: MIT](https://img.shields.io/badge/License-MIT-green.svg)](LICENSE)

[中文](README.md) | **English**

> **Edition Notice**: The current `main` branch is for **Microsoft Flight Simulator 2020**. For **DCS World**, switch to the [`dcs`](https://github.com/CangGuY/VStream-NTC/tree/dcs) branch and download the [`v0.1.0-dcs`](https://github.com/CangGuY/VStream-NTC/releases/tag/v0.1.0-dcs) Release (do not mix binaries between the two editions).
>
> | Edition | Branch | Release | Notes |
> | --- | --- | --- | --- |
> | **MSFS 2020 (Current)** | `main` | [`v0.1.0 (MSFS 2020)`](https://github.com/CangGuY/VStream-NTC/releases/tag/v0.1.0) | For Microsoft Flight Simulator 2020 (general DX11 edition) |
> | **DCS World** | [`dcs`](https://github.com/CangGuY/VStream-NTC/tree/dcs) | [`v0.1.0-dcs (DCS World)`](https://github.com/CangGuY/VStream-NTC/releases/tag/v0.1.0-dcs) | For DCS World (MT & ST, with helper-process bypass, ZIP offline packer, etc.) |

A **`d3d11.dll` proxy-layer VRAM virtualization and cold/hot tiered texture streaming engine** designed for DirectX 11 games (such as Microsoft Flight Simulator). By transparently stripping `Mip 0` from large BCn textures at runtime (and generating cold downsampled bases for oversized static `MipLevels == 1` textures), full-resolution texture data is stored compressed in a system-RAM LZ4 cache or a memory-mapped `.ntcpak` offline cold archive. Under high VRAM pressure, textures are dynamically promoted and evicted via LRU with hysteresis locking and safe deferred release, significantly reducing resident VRAM footprint on low-VRAM GPUs (e.g., 4 GB VRAM).

---

## Key Features

- **Zero-Intrusion DX11 COM Proxy (`d3d11.dll`)**
  - Transparently forwards system `d3d11.dll` exports via an x64 MASM trampoline table (`src/entry/trampoline_x64.asm`) and `exports.def`, and hooks `IDXGISwapChain::Present` / `Present1` using `MinHook`.
  - Uses `DeviceProxy`, `ContextProxy`, `Texture2DProxy`, and `SwapChainProxy` to transparently intercept resource creation, shader resource binding (`VS/PS/GS/HS/DS/CS*SetShaderResources`), Deferred Context command recording, and texture write paths.
- **Supported Formats**
  - Full support for **BC1, BC2, BC3, BC4, BC5, and BC7** (including `_TYPELESS`, `_UNORM`, `_UNORM_SRGB`, and `_SNORM` variants), paired with `TextureFingerprint` (`XXH3_64`) for format-family-normalized hash matching.
- **Dual Cold Storage & Offline Packing (`vstc_packer.exe`)**
  - **Runtime LZ4 Cold Cache**: Stores `Mip 0` compressed with LZ4 in system RAM (default limit `2048 MB`), and dynamically generates half- or quarter-resolution base textures for oversized `IMMUTABLE` `mips=1` textures.
  - **64-bit Memory-Mapped `.ntcpak` Cold Archive**: `vstc_packer.exe` scans dumped texture directories or the MSFS `Community` directory for DX9 FourCC / DX10 DDS textures and builds `.ntcpak` archives supporting `O(1)` hash lookup and zero-copy `MapViewOfFile` mapping (supporting `lz4`, built-in `neural` latent coding, `hybrid` mode, and optional `ntc` extensions).
  - **Multi-Backend Decoding**: Defaults to `Auto -> nodx12` (multi-threaded CPU AVX2/SIMD decoding + Pinned/StagingPool upload with zero extra resident DX12 VRAM overhead), with optional configuration to switch to the `dx12` Compute backend or load an external `libntc.dll`.
- **Concurrency Safety & High-VRAM Hysteresis Control**
  - **Hysteresis Watermarks & Cooldown Gates**: Triggers LRU eviction at `82%` high watermark down to the `72%` target while locking promotion until both physical VRAM and budget remain below `72%` for `10` consecutive frames; per-texture post-eviction cooldown of `180` frames / `3.0s` (bypassable below `60%` VRAM); global eviction cooldown of `20` frames / `500 ms`.
  - **Safe Deferred Release Queue (`DeferredReleaseQueue`)**: All evicted or retired `tex_full`, `srv_full`, `StagingPool` resources, and `ManagedTexture` metadata wait for **at least `8` frames + GPU Event Fence completion** with `SRWLOCK` (`DeferredBindGuard`) guarding concurrent Deferred Context bindings before release, plus a `5`-frame DXGI accounting grace period.
  - **TDR Guardrails & Lightweight Crash Capture**: Enforces per-frame upload byte budgets (default `16 MB`) and GPU timestamp monitoring (`> 2.5 ms` auto-pauses uploads for several frames); `DllMain` installs `VEH + UEF` to capture unhandled hardware exceptions with stage markers and write `VStream-NTC-crash.dmp`.

---

## Directory Structure

```text
VStream-NTC/
├── CMakeLists.txt             # CMake build configuration (x64 / C++20 / MASM)
├── LICENSE                    # MIT License (commercial use permitted with attribution)
├── README.md                  # Project documentation (Chinese)
├── README_EN.md               # Project documentation (English)
├── VStream-NTC.ini.example    # Runtime configuration example
├── src/
│   ├── core/                  # Core coordinator (VSTCCore), config loader, BCn utils, logging
│   ├── proxy/                 # ID3D11Device / DeviceContext / Texture2D / SwapChain proxies
│   ├── manager/               # SRVMap, TextureRegistry, LRUScheduler, DeferredReleaseQueue, VRAMMonitor
│   ├── streaming/             # WorkerThread, StagingPool, PinnedPool, StagingShadow, LZ4Cache, SPSC ring
│   ├── codec/                 # BCn CPU codec (AVX2), Neural Latent codec, optional libntc adapter
│   ├── gpu/                   # DX12 Compute backend and HLSL shaders
│   ├── pak/                   # .ntcpak binary format reader/writer and archive builder
│   ├── dump/                  # DDS parser and runtime texture dumper (F9 toggle)
│   ├── hash/                  # XXH3_64 texture fingerprinting
│   └── entry/                 # DLL entry, VEH/UEF, DXGI hooks, and x64 export trampolines
├── tools/
│   └── vstc_packer.cpp        # Offline .ntcpak packer and verifier CLI source
└── tests/
    ├── vstc_unit_test.cpp     # Unit tests for scheduler, deferred release, format parsing, and codecs
    ├── dx11_smoke_test.cpp    # End-to-end DX11 Debug Layer (DbgErr=0) smoke and concurrency stress tests
    └── vstc_bench.cpp         # Performance and VRAM footprint benchmarks
```

---

## Requirements & Build Guide

### Dependencies

- **Platform & Compiler**: Windows x64 + Visual Studio 2022/2026 MSVC (`x64` toolchain and `MASM` enabled)
- **Build Tools**: CMake >= 3.24 (Ninja recommended)
- **Third-Party Libraries** (`CMakeLists.txt` looks up `vcpkg` first and automatically falls back to CMake `FetchContent` from GitHub if not found):
  - `MinHook` (`v1.3.4`)
  - `lz4` (`v1.10.0`)
  - `xxHash` (`v0.8.3`)
- **Optional Dependency (NVIDIA RTXNTC)**:
  - This repository does not bundle upstream assets or NVIDIA SDK-licensed sources under `third_party/RTXNTC`. The project builds and runs out of the box without that directory. To enable `VSTC_HAS_LIBNTC_HEADERS=1` for official `libntc.dll` integration, clone [NVIDIA-RTX/RTXNTC](https://github.com/NVIDIA-RTX/RTXNTC) into `third_party/RTXNTC/` and reconfigure CMake.

### Build Steps (in `x64 Native Tools Command Prompt`)

#### Option 1: Using vcpkg (Recommended)

```bat
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release ^
  -DCMAKE_TOOLCHAIN_FILE=C:/vcpkg/scripts/buildsystems/vcpkg.cmake ^
  -DVCPKG_TARGET_TRIPLET=x64-windows-static-md
cmake --build build
```

#### Option 2: Without vcpkg (CMake FetchContent, requires internet)

```bat
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

Pass `-DVSTC_BUILD_TESTS=OFF` if you only need core binaries. Build artifacts are output to `build/` (and `build/test_bin/`):
- `d3d11.dll` (proxy DLL)
- `vstc_packer.exe` (offline cold archive packer)
- `vstc_unit_test.exe` / `vstc_smoke_test.exe` / `vstc_bench.exe` (when `VSTC_BUILD_TESTS=ON`)

### Running Tests

```bat
.\build\test_bin\vstc_unit_test.exe
.\build\test_bin\vstc_smoke_test.exe
```

---

## Deployment & Usage

> Prebuilt binaries require **Microsoft Visual C++ 2015–2022 Redistributable (x64)**.

### 1. Deploy the Proxy DLL
1. Place the built `d3d11.dll` next to the target game executable `.exe` (for example, inside the `MicrosoftFlightSimulator\` directory).
2. (Optional) Copy and rename `VStream-NTC.ini.example` to `VStream-NTC.ini` alongside `d3d11.dll` to customize runtime parameters.
3. Runtime logs are written to `VStream-NTC.log` in the same directory; press `F9` in-game to toggle runtime texture dumping (disabled by default).

### 2. Build an Offline `.ntcpak` Cold Archive with `vstc_packer.exe` (Optional)

```bat
vstc_packer.exe [--in <dump_or_community_dir> | --community] --out <archive.ntcpak> [options]
```

Common options:
- `--community`: Auto-locate the MSFS `Community` folder from `UserCfg.opt`
- `--codec neural|lz4|hybrid`: Cold archive codec (default `neural`; `hybrid` picks the smaller of `Neural` and `LZ4` for 16B/block formats)
- `--min-hits <N>`: Only pack dumped textures with hit count `>= N` (default `0`)
- `--threads <N>`: Worker thread count (defaults to logical core count)
- `--ntc-dir <dir>`: Optional directory containing official `<16hex>.ntc` streams
- `--limit <N>`: Maximum number of deduplicated textures to pack (useful for sampling tests)
- `--verify <pak>`: Verify `.ntcpak` memory-mapped mount, 64-bit offsets, hash lookup, and XXH32 checksums

---

## Configuration Reference (`VStream-NTC.ini` / Environment Variables)

`VSTC_*` environment variables take precedence over `VStream-NTC.ini` (INI keys may omit the `vstc_` prefix):

| INI Key | Environment Variable | Default | Description |
| --- | --- | --- | --- |
| `backend` | `VSTC_BACKEND` | `auto` | `auto` / `nodx12` / `dx12` (`auto` resolves to `nodx12`) |
| `gpu_backend` | `VSTC_GPU_BACKEND` | `true` | Allow GPU backend activation |
| `pak` / `pak_path` | `VSTC_PAK` | `vstream_assets.ntcpak` | Path to `.ntcpak` cold archive |
| `libntc` | `VSTC_LIBNTC` | `libntc.dll` | Path to optional official `libntc.dll` |
| `channel` | `VSTC_CHANNEL` | `auto` | Write-back channel: `auto` / `a` / `b` |
| `codec` | `VSTC_CODEC` | `auto` | Preferred cold codec: `auto` / `neural` / `lz4` |
| `frame_budget_mb` | `VSTC_FRAME_BUDGET_MB` | `16` | Max per-frame GPU upload budget for hot promotion (`1–64` MB) |
| `gpu_budget_ms` | `VSTC_GPU_BUDGET_MS` | `2.5` | Per-frame upload TDR duration threshold (ms) |
| `manage_mip1` | `VSTC_MANAGE_MIP1` | `true` | Manage downsampling of oversized static `MipLevels=1` textures |
| `mip1_min_dim` | `VSTC_MIP1_MIN_DIM` | `2048` | Minimum edge dimension for `mip1` management (`1024–8192`) |
| `max_promote_dim` | `VSTC_MAX_PROMOTE_DIM` | `4096` | Maximum texture dimension eligible for full-res promotion (`1024–16384`) |
| `lz4_ram_max_mb` | `VSTC_LZ4_RAM_MAX_MB` | `2048` | System RAM LZ4 cache cap (minimum `64` MB) |
| `dump` | `VSTC_DUMP` | `false` | Enable texture dumper automatically on startup |
| `dump_dir` | `VSTC_DUMP_DIR` | `<dll_dir>\vstc_dump` | Texture dump output directory |
| `dump_max_mb` | `VSTC_DUMP_MAX_MB` | `2048` | Texture dump disk quota (MB) |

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
