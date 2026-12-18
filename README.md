# VStream-NTC (DCS World)

[![License: MIT](https://img.shields.io/badge/License-MIT-green.svg)](LICENSE)

**中文** | [English](README_EN.md)

> **版本说明**：当前 `dcs` 分支为 **DCS World** 专用适配版；如需 **Microsoft Flight Simulator 2020** 版本，请切换至 [`main`](https://github.com/CangGuY/VStream-NTC/tree/main) 分支并下载 [`v0.1.0 (MSFS 2020)`](https://github.com/CangGuY/VStream-NTC/releases/tag/v0.1.0) Release（两个版本的二进制文件请勿混用）。
>
> | 版本 | 分支 | 对应 Release | 说明 |
> | --- | --- | --- | --- |
> | **MSFS 2020** | [`main`](https://github.com/CangGuY/VStream-NTC/tree/main) | [`v0.1.0 (MSFS 2020)`](https://github.com/CangGuY/VStream-NTC/releases/tag/v0.1.0) | 面向 Microsoft Flight Simulator 2020（通用 DX11 版） |
> | **DCS World（当前）** | `dcs` | [`v0.1.0-dcs (DCS World)`](https://github.com/CangGuY/VStream-NTC/releases/tag/v0.1.0-dcs) | 面向 DCS World（MT & ST，含辅助进程旁路、ZIP 离线打包等适配） |

面向 **DCS World**（多线程 MT `bin-mt\` 与单线程 ST `bin\`）移植与定制的零开销 Direct3D 11（`d3d11.dll`）代理层显存虚拟化与离线 `.ntcpak` 资源打包工具。在不修改游戏本体的前提下，于 4–8 GB 显存显卡上通常可降低约 **35–60%** 的专用显存占用（具体视显卡、场景与画质设置而定）。

---

## DCS World 专属适配特性

- **辅助进程透明旁路（`src/entry/process_filter.h`）**
  - DCS World 在 `bin\` 目录中与 `DCS.exe` 同级存放了 `edCefRenderProcess.exe`、`edCefCrashpadProcess.exe`、`DCS_updater.exe`、`edm_tool.exe`、`luae.exe`、`dcs_launcher.exe` 等辅助进程。这些进程将直接透明透传至 `System32\d3d11.dll`，不打开 `VStream-NTC.log`，也不挂载 VEH/UEF。
  - 可通过环境变量 `VSTC_ALLOW_PROCESS`（逗号或分号分隔的进程名白名单）在 INI 与日志初始化之前显式限定激活进程。
- **进程内辅助调用方过滤**
  - 防止内置 Chromium/CEF（`libcef.dll`、`edWebviewBrowser.dll`、`lua-gui_webview.dll`）及媒体/ANGLE 模块抢占 `dx11backend.dll` 的主 `VSTCCore` 设备槽位。
- **DCS DXGI SwapChain 与 DLSS / NVAPI / VR 兼容性**
  - 在 `IDXGIFactory::CreateSwapChain` 与 `IDXGIFactory2::CreateSwapChainForHwnd` 中使用 COM 标识匹配（`IsSameComObject`），正确处理 DCS 直接传入 `IDXGIDevice*` 的场景。
  - 即使经过 `QueryInterface(IDXGISwapChain1..4)`，仍同时挂钩 `IDXGISwapChain::Present` 与 `IDXGISwapChain1::Present1`。
  - 在 `DeviceProxy` / `ContextProxy` / `SwapChainProxy` 中透传 `ID3D10Multithread`、`ID3DUserDefinedAnnotation`、`ID3D11VideoDevice`/`Context` 及 NVIDIA/NGX/NVAPI/OpenVR 私有 IID，确保 **DLSS（`nvngx_dlss.dll`）**、**Reflex** 与 **VR** 正常协同工作。
- **矩形机身/座舱纹理门槛**
  - 托管满足 `Width >= 512`、`Height >= 512` 且 `max(Width, Height) >= 1024` 的纹理（覆盖 DCS 常见的 `4096x1024`、`2048x1024`、`2048x512`、`1024x512` 涂装与座舱面板，同时跳过小尺寸 UI/图标），并将单 Mip 切片上限 `kMaxSingleMipSliceBytes` 提升至 `128 MB`。
- **原生 DCS `.zip` + 散装 `.dds` 离线打包器（`vstc_packer.exe`、`src/pak/zip_reader.cpp`）**
  - 内置零依赖 ZIP32/ZIP64 与早停式 RFC-1951 Deflate 读取器，可直接扫描 DCS 的 `Bazar`、`CoreMods`、`Mods` 及 `Saved Games\DCS\Liveries` 纹理压缩包，无需解压约 160 GB `.zip` 文件，并自动跳过受保护/加密的归档。
- **低内存占用的 `.ntcpak` 读取与地形待机缓存清理**
  - DCS 版中 `pak_mmap` 默认设为 `false`：仅在内存中保留约 1.4 MB 的紧凑索引，配合按需定位 `ReadFile` 读取负载，避免 `MapViewOfFile` 占满系统内存。
  - DCS 版中 `purge_terrain_cache` 默认设为 `true`：初始化时对 `Mods\terrains\*\(surface|Map|Scenes)\*.{surface5,sup5,ng5,scn5}` 执行 `FILE_FLAG_NO_BUFFERING` 打开后立即关闭，以清理 Windows 对 DCS 地形文件的待机内存缓存。
  - `pak`、`dump_dir`、`libntc` 的相对路径均基于 `d3d11.dll` 所在目录解析，确保 `bin-mt\VStream-NTC.ini` 中的 `pak = ..\bin\vstream_assets.ntcpak` 稳定生效。

---

## 安装与使用（DCS World）

> 运行需系统已安装 **Microsoft Visual C++ 2015–2022 Redistributable (x64)**。

1. 将 `d3d11.dll`、`vstc_packer.exe` 以及 `VStream-NTC.ini`（从 `VStream-NTC.ini.example` 复制并重命名）放入 **`<DCS World>\bin\`** 与 **`<DCS World>\bin-mt\`**。
2. 在 `<DCS World>\bin-mt\VStream-NTC.ini` 中设置 `pak = ..\bin\vstream_assets.ntcpak`，即可让 `bin` 与 `bin-mt` 共享同一份 `.ntcpak` 冷库。
3. **（推荐，可选）** 构建离线 `.ntcpak` 冷库，以磁盘压缩 Mip 0 替代运行期系统内存 LZ4 缓存：
   - **仅打包机体 + 座舱 + 涂装（速度快、体积小）**：
     ```powershell
     & "<DCS World>\bin\vstc_packer.exe" --dcs --dcs-scope aircraft --codec hybrid
     ```
   - **完整打包 DCS（机体 + 地形 + 核心 + 涂装）**：
     ```powershell
     & "<DCS World>\bin\vstc_packer.exe" --dcs --dcs-scope all --codec hybrid
     ```
   - 未指定 `--out` 时，默认输出至 `<DCS World>\bin\vstream_assets.ntcpak`。
   - 其他常用参数：`--dcs-dir <path>`、`--dcs-scope aircraft|terrains|liveries|core|all`、`--in <extra_dir>`（可重复）、`--no-zip`、`--codec neural|lz4|hybrid`、`--min-hits <N>`、`--threads <N>`、`--ntc-dir <dir>`、`--limit <N>`、`--verify <pak>`。
4. 运行日志输出至同级目录 `VStream-NTC.log`；游戏内按 `F9` 可切换运行期纹理转储（默认关闭）。

### 卸载 / 停用

从 `<DCS World>\bin\` 与 `<DCS World>\bin-mt\` 中删除 `d3d11.dll`（及可选删除 `VStream-NTC.ini`、`VStream-NTC.log`、`vstream_assets.ntcpak`）即可完全移除，游戏本体文件不会被修改。

---

## 配置项参考（`VStream-NTC.ini` / 环境变量）

`VSTC_*` 环境变量优先级高于 `VStream-NTC.ini`（INI 中键名也可省略 `vstc_` 前缀）：

| INI 键名 | 环境变量 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `backend` | `VSTC_BACKEND` | `auto` | `auto` / `nodx12` / `dx12`（代码默认 `auto -> nodx12`；`VStream-NTC.ini.example` 显式设为 `nodx12`） |
| `gpu_backend` | `VSTC_GPU_BACKEND` | `true` | 是否允许启用 GPU 后端 |
| `pak` / `pak_path` | `VSTC_PAK` | `vstream_assets.ntcpak` | `.ntcpak` 冷库路径（相对路径相对于 `d3d11.dll` 所在目录解析） |
| `pak_mmap` | `VSTC_PAK_MMAP` | `false` | 是否对 `.ntcpak` 使用 `MapViewOfFile`（DCS 默认 `false`，使用内存索引 + 定位 `ReadFile`） |
| `purge_terrain_cache` | `VSTC_PURGE_TERRAIN_CACHE` | `true` | 初始化时是否清理 DCS 地形文件（`.surface5`/`.sup5`/`.ng5`/`.scn5`）的 Windows 待机内存缓存 |
| `libntc` | `VSTC_LIBNTC` | `libntc.dll` | 可选官方 `libntc.dll` 路径 |
| `channel` | `VSTC_CHANNEL` | `auto` | 回写通道：`auto` / `a` / `b` |
| `codec` | `VSTC_CODEC` | `auto` | 首选冷库解码器：`auto` / `neural` / `lz4` |
| `frame_budget_mb` | `VSTC_FRAME_BUDGET_MB` | `16` | 每帧热升阶最大 GPU 上传量（`1–64` MB） |
| `gpu_budget_ms` | `VSTC_GPU_BUDGET_MS` | `2.5` | 单帧上传 TDR 耗时阈值（ms） |
| `manage_mip1` | `VSTC_MANAGE_MIP1` | `true` | 是否托管超大静态 `MipLevels=1` 贴图降采样 |
| `mip1_min_dim` | `VSTC_MIP1_MIN_DIM` | `2048` | `mip1` 托管最小边长门槛（`1024–8192`） |
| `max_promote_dim` | `VSTC_MAX_PROMOTE_DIM` | `4096` | 允许升阶到全分辨率的最大贴图边长（`1024–16384`） |
| `lz4_ram_max_mb` | `VSTC_LZ4_RAM_MAX_MB` | `2048` | 运行时系统内存 LZ4 缓存上限（最小 `64` MB） |
| `dump` | `VSTC_DUMP` | `false` | 启动时是否自动开启纹理转储 |
| `dump_dir` | `VSTC_DUMP_DIR` | `<dll_dir>\vstc_dump` | 转储输出目录 |
| `dump_max_mb` | `VSTC_DUMP_MAX_MB` | `2048` | 转储配额上限（MB） |
| *(仅环境变量)* | `VSTC_ALLOW_PROCESS` | 空 | 逗号或分号分隔的进程名白名单，在 INI/日志初始化前生效 |

---

## 从源码构建（Windows x64 / MSVC + Ninja + vcpkg）

需要为 `x64-windows-static-md` 三元组安装 `vcpkg` 依赖包：`lz4`、`minhook`、`xxhash`（若未检测到 `vcpkg` 包，CMake 亦支持通过 `FetchContent` 拉取）。

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release `
  -DCMAKE_TOOLCHAIN_FILE=C:/vcpkg/scripts/buildsystems/vcpkg.cmake `
  -DVCPKG_TARGET_TRIPLET=x64-windows-static-md
cmake --build build --clean-first
```

以 `/W4 /WX` 零警告编译，构建产物包括：
- `build\d3d11.dll`（及 `build\test_bin\d3d11.dll`）— DX11 代理 DLL
- `build\vstc_packer.exe` — 离线 DCS `.zip`/`.dds` → `.ntcpak` 打包工具
- `build\test_bin\vstc_unit_test.exe` — 单元测试（LRU 滞回、BC2/BC4、进程过滤、ZIP/Deflate 等）
- `build\test_bin\vstc_smoke_test.exe` — D3D11 Debug Layer 端到端 GPU 冒烟测试
- `build\test_bin\vstc_bench.exe` — 编解码与流式性能基准测试

---

## AI 使用说明

为保持项目开发、文档编写与发布过程的透明性，特此声明：

- **说明文档生成**：本项目的说明文档（包括中英文 `README.md` / `README_EN.md` 及相关功能与配置说明）使用 AI 生成与整理。
- **技术资料查阅**：在项目开发与研究过程中，使用了 AI 辅助查阅、检索与梳理相关技术资料与接口规范。
- **打包与上传发布**：本项目的归档打包、开源协议配置以及向 GitHub 仓库与 Release 的上传发布流程均由 AI 协助完成。
- 如说明文档中存在表述偏差或与代码实际行为不一致之处，请以仓库中的实际源码为准，欢迎通过 Issue 或 Pull Request 指正。

---

## 致谢

特别感谢 **Google Antigravity** 与 **Gemini 4 Neon（基米氖）** 在本项目文档撰写、技术资料查阅、归档打包以及开源发布过程中提供的支持与协助。

---

## 开源协议与第三方说明

### 开源协议

本项目基于 **[MIT License](LICENSE)** 开源发布。你可以自由地使用、复制、修改、合并、发布、分发、再许可及**商业使用**本项目，仅需在副本或重要衍生部分中**保留原版权声明与许可声明（署名）**。本软件按“现状（AS IS）”提供，不附带任何明示或暗示的担保。

### 第三方组件

- 依赖与链接了以下优秀开源组件（构建时通过 `vcpkg` 或 CMake `FetchContent` 引入）：
  - [MinHook](https://github.com/TsudaKageyu/minhook)
  - [LZ4](https://github.com/lz4/lz4)
  - [xxHash](https://github.com/Cyan4973/xxHash)
- 可选扩展接口遵循 [NVIDIA-RTX/RTXNTC](https://github.com/NVIDIA-RTX/RTXNTC) 接口约定（本项目未附带其 SDK 文件）。
