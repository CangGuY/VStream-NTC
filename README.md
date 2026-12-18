# VStream-NTC

[![License: MIT](https://img.shields.io/badge/License-MIT-green.svg)](LICENSE)

**中文** | [English](README_EN.md)

> **版本说明**：当前 `main` 分支为 **Microsoft Flight Simulator 2020** 版本；如需 **DCS World** 版本，请切换至 [`dcs`](https://github.com/CangGuY/VStream-NTC/tree/dcs) 分支并下载 [`v0.1.0-dcs`](https://github.com/CangGuY/VStream-NTC/releases/tag/v0.1.0-dcs) Release（两个版本的二进制文件请勿混用）。
>
> | 版本 | 分支 | 对应 Release | 说明 |
> | --- | --- | --- | --- |
> | **MSFS 2020（当前）** | `main` | [`v0.1.0 (MSFS 2020)`](https://github.com/CangGuY/VStream-NTC/releases/tag/v0.1.0) | 面向 Microsoft Flight Simulator 2020（通用 DX11 版） |
> | **DCS World** | [`dcs`](https://github.com/CangGuY/VStream-NTC/tree/dcs) | [`v0.1.0-dcs (DCS World)`](https://github.com/CangGuY/VStream-NTC/releases/tag/v0.1.0-dcs) | 面向 DCS World（MT & ST，含辅助进程旁路、ZIP 离线打包等适配） |

面向 DirectX 11 游戏（如 Microsoft Flight Simulator）的 **`d3d11.dll` 代理层显存虚拟化与冷热分级流式引擎**。通过在运行期透明剥离大型 BCn 纹理的 `Mip 0`（并对大尺寸 `MipLevels == 1` 静态纹理进行冷态降采样），将完整纹理数据压缩存放于系统内存 LZ4 缓存或内存映射的 `.ntcpak` 离线冷库中，并在显存高水位压力下配合延迟释放与滞回锁按 LRU 动态升阶/淘汰，从而在低显存显卡（如 4 GB VRAM）上显著降低常驻显存占用。

---

## 核心特性

- **零侵入 DX11 COM 代理（`d3d11.dll`）**
  - 通过 x64 MASM 跳板表（`src/entry/trampoline_x64.asm`）与 `exports.def` 透明转发系统 `d3d11.dll` 导出函数，并借助 `MinHook` 拦截 `IDXGISwapChain::Present` / `Present1`。
  - 使用 `DeviceProxy`、`ContextProxy`、`Texture2DProxy`、`SwapChainProxy` 透明拦截资源创建、着色器绑定（`VS/PS/GS/HS/DS/CS*SetShaderResources`）、延迟上下文（Deferred Context）命令录制及纹理写入路径。
- **支持格式**
  - 完整支持 **BC1、BC2、BC3、BC4、BC5、BC7**（含 `_TYPELESS`、`_UNORM`、`_UNORM_SRGB`、`_SNORM` 变体），配合 `TextureFingerprint`（XXH3_64）做格式家族归一化哈希匹配。
- **双通道冷存储与离线打包（`vstc_packer.exe`）**
  - **运行时 LZ4 冷库**：`Mip 0` 在内存中使用 LZ4 压缩存放（默认上限 `2048 MB`），`mips=1` 超大 `IMMUTABLE` 纹理动态生成半分辨率/四分之一分辨率低模底座。
  - **`.ntcpak` 64-bit 内存映射冷库**：`vstc_packer.exe` 支持扫描转储目录或 MSFS `Community` 目录中的 DX9 FourCC / DX10 DDS 纹理，生成支持 `O(1)` 哈希查找与 `MapViewOfFile` 零拷贝映射的 `.ntcpak` 归档（支持 `lz4`、内置 `neural` 潜在编码、混合模式及可选 `ntc` 扩展）。
  - **多后端解码**：默认 `Auto -> nodx12`（CPU AVX2/SIMD 多线程解码 + Pinned/StagingPool 上传，零额外 DX12 常驻显存开销），亦可通过配置切换 `dx12` Compute 后端或加载外置 `libntc.dll`。
- **并发安全与显存高压滞回控制**
  - **滞回水线 + 冷却门禁**：高水位 `82%` 触发 LRU 淘汰至目标 `72%` 并锁定升阶，需连续 `10` 帧真实物理显存与预算均低于 `72%` 才解锁；单纹理淘汰后具备 `180` 帧 / `3.0s` 冷却期（显存低于 `60%` 时允许绕过）；全局淘汰冷却 `20` 帧 / `500 ms`。
  - **安全延迟释放队列（`DeferredReleaseQueue`）**：所有淘汰或退役的 `tex_full`、`srv_full`、`StagingPool` 资源及 `ManagedTexture` 元数据均需等待 **至少 `8` 帧 + GPU Event Fence 完成** 并配合 `SRWLOCK`（`DeferredBindGuard`）保护延迟上下文并发绑定后才释放，外加 `5` 帧 DXGI 统计宽限期。
  - **TDR 护栏与轻量化崩溃现场捕获**：每帧上传字节预算上限（默认 `16 MB`）与 GPU 时间戳监控（`> 2.5 ms` 自动暂停数帧）；`DllMain` 注册 `VEH + UEF`，捕获未处理硬件异常并输出阶段标记与 `VStream-NTC-crash.dmp`。

---

## 目录结构

```text
VStream-NTC/
├── CMakeLists.txt             # CMake 构建配置 (x64 / C++20 / MASM)
├── LICENSE                    # MIT 开源协议（允许署名商用）
├── README.md                  # 项目说明文档（中文）
├── README_EN.md               # 项目说明文档（English）
├── VStream-NTC.ini.example    # 运行期配置文件示例
├── src/
│   ├── core/                  # 核心调度器 (VSTCCore)、配置加载、BCn 工具、日志
│   ├── proxy/                 # ID3D11Device / DeviceContext / Texture2D / SwapChain 代理
│   ├── manager/               # SRVMap、TextureRegistry、LRUScheduler、DeferredReleaseQueue、VRAMMonitor
│   ├── streaming/             # WorkerThread、StagingPool、PinnedPool、StagingShadow、LZ4Cache、SPSC 环形队列
│   ├── codec/                 # BCn CPU 编解码 (AVX2)、Neural Latent 编解码、可选 libntc 适配层
│   ├── gpu/                   # DX12 Compute 后端与 HLSL 着色器
│   ├── pak/                   # .ntcpak 二进制格式读写与构建器
│   ├── dump/                  # DDS 解析与运行期纹理转储器 (F9 开关)
│   ├── hash/                  # XXH3_64 纹理指纹计算
│   └── entry/                 # DLL 入口、VEH/UEF、DXGI Hook 与 x64 导出跳板
├── tools/
│   └── vstc_packer.cpp        # 离线 .ntcpak 打包与校验工具源码
└── tests/
    ├── vstc_unit_test.cpp     # 调度器、延迟释放、格式解析与编解码单元测试
    ├── dx11_smoke_test.cpp    # DX11 Debug Layer (DbgErr=0) 端到端冒烟与并发压测
    └── vstc_bench.cpp         # 性能与显存占用对比基准测试
```

---

## 环境要求与构建指南

### 依赖项

- **平台与编译器**：Windows x64 + Visual Studio 2022/2026 MSVC（需启用 `x64` 工具链与 `MASM`）
- **构建工具**：CMake >= 3.24（推荐搭配 Ninja）
- **第三方库**（`CMakeLists.txt` 优先通过 `vcpkg` 查找，未检测到时会自动使用 CMake `FetchContent` 从 GitHub 拉取）：
  - `MinHook` (`v1.3.4`)
  - `lz4` (`v1.10.0`)
  - `xxHash` (`v0.8.3`)
- **可选依赖（NVIDIA RTXNTC）**：
  - 本仓库未打包体积庞大的 `third_party/RTXNTC` 上游素材与受 NVIDIA SDK 许可约束的源码。代码已完整支持在无该目录时默认编译运行；如需启用 `VSTC_HAS_LIBNTC_HEADERS=1` 以对接官方 `libntc.dll`，可自行将官方 [NVIDIA-RTX/RTXNTC](https://github.com/NVIDIA-RTX/RTXNTC) 克隆到 `third_party/RTXNTC/` 后重新执行 CMake 配置。

### 编译步骤（在 `x64 Native Tools Command Prompt` 下）

#### 方式一：使用 vcpkg（推荐）

```bat
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release ^
  -DCMAKE_TOOLCHAIN_FILE=C:/vcpkg/scripts/buildsystems/vcpkg.cmake ^
  -DVCPKG_TARGET_TRIPLET=x64-windows-static-md
cmake --build build
```

#### 方式二：无 vcpkg（CMake FetchContent 自动拉取依赖，需联网）

```bat
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

若仅需构建核心产物，也可传入 `-DVSTC_BUILD_TESTS=OFF`。编译成功后将在 `build/`（及 `build/test_bin/`）生成：
- `d3d11.dll`（代理 DLL）
- `vstc_packer.exe`（离线冷库打包工具）
- `vstc_unit_test.exe` / `vstc_smoke_test.exe` / `vstc_bench.exe`（若开启 `VSTC_BUILD_TESTS=ON`）

### 运行测试

```bat
.\build\test_bin\vstc_unit_test.exe
.\build\test_bin\vstc_smoke_test.exe
```

---

## 部署与使用

> 运行预编译版本需系统已安装 **Microsoft Visual C++ 2015–2022 Redistributable (x64)**。

### 1. 部署代理 DLL
1. 将编译好的 `d3d11.dll` 放置在游戏主程序 `.exe` 同级目录下（例如 `MicrosoftFlightSimulator\` 目录）。
2. （可选）将 `VStream-NTC.ini.example` 复制并重命名为 `VStream-NTC.ini` 放在 `d3d11.dll` 同级目录进行参数定制。
3. 运行日志默认输出到同级目录 `VStream-NTC.log`；游戏内按 `F9` 可切换运行期纹理转储（默认关闭）。

### 2. 使用 `vstc_packer.exe` 构建 `.ntcpak` 冷库（可选）

```bat
vstc_packer.exe [--in <dump_or_community_dir> | --community] --out <archive.ntcpak> [options]
```

常用参数：
- `--community`：从 `UserCfg.opt` 自动定位 MSFS `Community` 目录
- `--codec neural|lz4|hybrid`：冷库压缩编码器（默认 `neural`；`hybrid` 对 16B/block 格式自动取 `Neural` 与 `LZ4` 较小者）
- `--min-hits <N>`：仅打包命中次数 `>= N` 的转储纹理（默认 `0`）
- `--threads <N>`：工作线程数（默认为逻辑核心数）
- `--ntc-dir <dir>`：可选官方 `<16hex>.ntc` 流目录
- `--limit <N>`：限制最多打包的去重贴图数量（便于抽样测试）
- `--verify <pak>`：校验 `.ntcpak` 内存映射挂载、64 位偏移、哈希查找与 XXH32 校验和

---

## 配置项参考（`VStream-NTC.ini` / 环境变量）

`VSTC_*` 环境变量优先级高于 `VStream-NTC.ini`（INI 中键名也可省略 `vstc_` 前缀）：

| INI 键名 | 环境变量 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `backend` | `VSTC_BACKEND` | `auto` | `auto` / `nodx12` / `dx12`（`auto` 解析为 `nodx12`） |
| `gpu_backend` | `VSTC_GPU_BACKEND` | `true` | 是否允许启用 GPU 后端 |
| `pak` / `pak_path` | `VSTC_PAK` | `vstream_assets.ntcpak` | `.ntcpak` 冷库路径 |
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
