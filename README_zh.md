[English](README.md) | [简体中文](README_zh.md)

# OrigamiKingRecomp（《纸片马里奥：折纸国王》PC 静态重编译版）

<a href="https://recomplauncher.com/game/origamikingrecomp"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

基于 [`13SentinelsRecomp`](https://github.com/WenVil/13SentinelsRecomp) 与上游 [`peiikai/LASRecomp`](https://github.com/peiikai/LASRecomp) 构建的 **《纸片马里奥：折纸国王》**（Nintendo Switch）Windows x86-64 / 原生 Vulkan 1.3 静态重编译移植项目。

---

## 1. 项目简介、公测定位与版权声明

- **当前版本阶段：** **`v0.1.0-beta.6`（Public Beta 公测版）** — 原生 Windows x86-64 / Vulkan 1.3 运行时。
  - **`v0.1.0-beta.6` 核心更新要点：**
    - **Horizon OS 核心亲和性、优先级调度与条件变量规范：** 按 `main.npdm` 真实解析 `AllowedCoreMask`（`0x7`）与 `DefaultCore`（`0`）驱动 `svcGetInfo(0)`，将 Horizon Core 0–2 映射至独立 P-core 逻辑核（同核客机线程物理串行、渲染线程避开 Core 0），并修正带超时条件变量转入 `WAIT_MUTEX` 的唤醒交接逻辑，从底层修复长时游玩下的 AngelScript GC/脚本并发竞态（`runtime/kernel.c`、`runtime/main.c`、`runtime/platform/windows.c`）。
    - **描述符池并发加固、三大哈希表动态扩容与去历史污染：** 消除异步渲染队列下的描述符池并发 Double-Free/UAF 并保持 `DescPoolReg` O(1) 槽位复用；将 `prog_tab` / `pipe_tab` / `g_cs_tab` 统一升级为自动 2× 扩容开放寻址哈希表（`PtrHashTab`）；移除非塞尔达作品的 `4x` 堆放大与硬编码 AOC 基准 ID（`runtime/nvn/objects.c`、`runtime/nvn/vulkan/exec_p0.h`、`runtime/hle/heaps.c`、`runtime/services/misc.c`）。
    - **`TexBackend` 显存预算 LRU 淘汰与 `views_forget` / `vc_tab` 性能优化：** 接入 `VK_EXT_memory_budget` 动态软上限与帧边界安全 LRU 淘汰（精确计入 ASTC 软解 RGBA8 占用、严格保护 GPU 写入目标与当前帧热纹理、支持按需透明重建上传，并在 VAMM 解映射时在渲染线程联动清扫残留纹理），`[vk] memory` 日志补齐 `blockCount` 与纹理淘汰统计；将 `views_forget()` 优化为 O(k) 侵入式链表且仅在真实删视图时递增 `vk_view_gen++`；修复 `vc_tab` 删除断链并改用规范墓碑压缩、常规提交回收与 O(1) 侵入式 LRU（`GAMELIB_ID` 保持不变，老玩家现有 `lasgame_*.dll` 无需重编即可直接升级）。
- **唯一支持的游戏版本：** **`v1.0.1`**
  - Title ID：`0100A3900C3E2000`
  - `exefs/main` Build ID：`E74395F066FD8CCB51EC17B39B3DA2C8CF520089`（短前缀：`E74395F066FD8CCB`）
  - 启动器校验阶段会自动拦截并拒绝其他不匹配版本。

> **重要版权与合规声明：**  
> 本仓库与所有发行包均**不包含**任何任天堂游戏 ROM、NSO 可执行文件、RomFS 美术/音频资源、系统固件、解密密钥（`prod.keys`）、存档或预编译游戏 DLL（`lasgame_*.dll`）。  
> 玩家必须使用本人合法提取的正版备份，且必须提前自行解包为包含 **`exefs/` 与 `romfs/`** 的文件夹。发行包刻意未内置 `.nsp`/`.xci` 解包器（`nx_extract.exe`），以免强迫普通玩家额外安装 `.NET 9.0` 运行库。

---

## 2. 玩家快速上手（Quick Start）与推荐设置

### 运行环境要求
- **操作系统：** Windows 10 / 11（64 位）
- **处理器：** 支持 **AVX2** 指令集的 x86-64 CPU（`-march=x86-64-v3`，启动时自动检测）
- **显卡：** 支持 **Vulkan 1.3** 的显卡及最新官方驱动（系统 `vulkan-1.dll`）

### 从零到进游戏五步流程（`OrigamiKingRecomp-v0.1.0-beta.6-windows.zip`）
1. **解压发行包**：将 `OrigamiKingRecomp-v0.1.0-beta.6-windows.zip` 解压至**无中文字符、非系统保护**的可写目录（切勿放入 `Program Files` 等只读受限目录）。
2. **启动程序**：双击 `OrigamiKingRecomp.exe` *(**无需安装 MSYS2、Python 或任何外部编译器** —— 发行包已内置独立 `lasgen` 代码生成器与精简预构建 `Zig 0.17.0` 工具链；亦内置 [`recomplauncher.json`](recomplauncher.json) 支持 RecompLauncher 一键接入)*。
3. **选择游戏目录**：点击浏览并选择已解包好的文件夹（需直接包含 `exefs/` 与 `romfs/` 子目录）。
4. **等待一次性本机重编译**：首次启动将全自动把你自备的 Switch 机器码重编译为原生 `lasgame_E74395F066FD8CCB.dll`。
5. **首次启动着色器编译与进入游玩**：空缓存首次进游戏前，会先展示带动画的**着色器缓存编译进度界面**，一次性预编译全部 **748 条已验证变体 + 全游戏 449 个独立 Compute 着色器**（视 CPU/GPU 约 **30–120 秒**，仅首次需要）并保存 `cache/vk_pipelines.bin`，完成后再启动游戏与音频（彻底杜绝黑屏有声与局内 Compute 卡顿）；后续启动命中磁盘缓存将快速进入游戏。游戏内随时按 **`F1`** 调整分辨率、帧率与键位。

### 显卡显存分档推荐配置（`F1 -> 画面与显示`）

*（主机底座基准分辨率：3D `1600×900` / UI `1920×1080`）*

| 显卡显存档位 | 推荐内部分辨率 | 缩放滤镜 | 着色器编译 | 抗锯齿 | 说明 |
|---|---|---|---|---|---|
| **4 GB 显存** *（如 RTX 3050 Laptop）* | **`1.0x`**（原生 `900p` 3D）或 **`1.2x`**（真 `1080p` 3D，甜点档） | **`Bilinear`** *（默认）* | **`Async` 异步** *（默认）* | 关闭或 **`SMAA`** | **不建议开启 `2.0x`（4K UI）**，避免 4 GB 显存爆预算引发系统内存换页卡顿 |
| **6 GB 显存** | **`1.2x`**（`1080p`）或 **`1.5x`**（`1350p` 3D） | **`Bilinear`** 或 `AMD FSR 1` | **`Async` 异步** *（默认）* | **`SMAA`** | 兼顾高清晰度与显存余量 |
| **8 GB 及以上显存** | **`1.5x`**（`1350p`）或 **`2.0x`**（`1800p` 3D / `4K` UI） | **`Bilinear`** *（低倍率放大时可选 `AMD FSR 1`）* | **`Async`** *（或 `Sync`）* | **`SMAA`** | 适合 2K/4K 高分屏追求极致观感 |

- **关于画面滤镜选择**：本作默认采用干净的 **`Bilinear`（双线性）**（`Auto` 自动档默认解析为 `Bilinear`），避免 FSR 1.0 锐化把游戏原生纸板纤维纹理、折痕放大出噪点“脏感”；如需超分锐化，可在 `F1` 菜单手动开启已柔化调优的 **`AMD FSR 1`**（`RCAS 0.9 stops`）及 **`SMAA`** 抗锯齿。

---

## 3. 操作说明、热键与“神祇之手”无陀螺仪设置

> **【重点提示】键盘 / Xbox 等无陀螺仪手柄游玩“神祇之手（1,000-Fold Arms）”必看：**  
> PC 键鼠与无陀螺仪手柄默认不发送 Switch 体感姿态数据。进入存档游戏后，请务必按：  
> **`Enter`（Switch `+` 键） → `E`（Switch `R` 键）** 打开游戏内设置菜单，将 **体感操作（Motion Controls）** 切换为 **关（Off）**，即可全程使用左摇杆（`WASD` / 摇杆）稳定瞄准操作！

### 全局快捷键 *(可在 `F1 -> 控制与键位映射` 自定义)*

| 默认按键 | 手柄替代按键 | 功能说明 |
|---|---|---|
| **`F1`** | **`Minus + Plus`** 或 **`Home/Guide`** | 打开 / 关闭游戏内设置面板（保存至 `origamiking.ini`） |
| **`F2`** | — | 循环切换性能监控 HUD（`关闭` → `仅 FPS` → `详细监控`） |
| **`F3`** | — | 循环切换快进倍速（`1x` → `2x` → `3x`，倍速时自动静音） |
| **`F11`** / **`Alt+Enter`** | — | 切换无边框全屏 / 窗口模式 |

### 默认键盘映射表 *(已按 [`runtime/hle/bindings.c`](runtime/hle/bindings.c) 源码逐项核实)*

| Switch 逻辑按键 | 默认键盘按键 | 备注 |
|---|---|---|
| **左摇杆（移动 / 瞄准）** | **`W` / `S` / `A` / `D`** | 上 / 下 / 左 / 右 |
| **右摇杆（视角）** | **小键盘 `8` / `5` / `4` / `6`** | 可在 `F1` 内自由改绑为鼠标或其它按键 |
| **十字方向键** | **方向键 `↑` / `↓` / `←` / `→`** | — |
| **`A` / `B` / `X` / `Y`** | **`J` / `K` / `L` / `I`** | — |
| **`L` / `R`** | **`Q` / `E`** | 游戏内菜单切换页签等 |
| **`ZL` / `ZR`** | **`1` / `3`** | — |
| **`L3` / `R3`（摇杆按下）** | **`F` / `R`** | — |
| **`Plus (+)` / `Minus (-)`** | **`Enter` / `Backspace`** | 暂停菜单 / 地图与提示 |

- **即插即用手柄与改键**：通过 SDL3 自动识别 Xbox、PlayStation、Nintendo Pro 等主流手柄（默认 **任天堂物理布局 `A↔B、X↔Y`**，支持一键切换 **Xbox 字母布局**）；`F1 -> 控制与键位映射` 支持重绑全部键盘键位、鼠标五键与滚轮及全局热键。

### 着色器编译模式（`Sync` 同步 vs `Async` 异步 · 默认推荐）

| 模式 | 工作机制 | 适用场景 |
|---|---|---|
| **`Async` 异步编译 *（默认 · 推荐）*** | 开机预编译界面会先编完并缓存全部 748 条随仓变体与全部 449 个独立 Compute 着色器；后续遇到新关卡首次出现的图形变体时在高优先级后台线程编译，不阻塞主渲染线程 | 全程丝滑且彻底消除 Compute 编译卡顿；仅在首次遇到全新图形变体的 **前 1–3 帧**可能轻微延迟显现 |
| **`Sync` 同步编译** | 录制队列严格等待当前未缓存图形管线编译完毕后再提交绘制 | 彻底杜绝新特效延迟显现或首见缺失，代价是在首次踏入新场景时出现短暂卡顿 |

---

## 4. 60 FPS 实验性模式专题说明

- **开启与热切换方式**：默认采用原生稳态 **`30 FPS`**；游戏中随时按 **`F1` → 画面与显示 → 游戏帧率上限** 即可在 **`30 FPS (原生稳定 · 默认)`** 与 **`60 FPS (实验性)`** 间即时热切换，**无需重启游戏**。
- **底层实现特点（[`runtime/hle/ok_fps.c`](runtime/hle/ok_fps.c)）**：纯运行时通过 HLE 接管 `FrameController::Tick`（经 `sead::IDelegate` 间接派发拦截），将动态时间步长下限由 `[2, 4]` 放宽至 **`[1, 4]`**，同时**始终保持 `root_rate = 1.0f` 不变**（避免双重折半、并在偶发掉帧时通过动态步长 `2..4` 规避慢动作）；同步切换 `RenderManager` 的 `PresentInterval`（`2` ↔ `1`），并在播放 **`.webm` 预渲染剧情视频** 期间自动临时回落至 **`30 FPS`**，确保视频音画与垂直同步节奏正常。
- **已知实验性副作用与应对办法**：
  1. 部分 2D 菜单动画、UI 过渡及按帧计数的过场演出播放速度偏快；
  2. 战斗中的踩踏 / 锤击指令（Action Command）最佳时机判定窗口体感变窄；
  3. 原版引擎中后期存在少量直接绑定 30 FPS 帧计数的脚本事件（如部分机关、追逐战、定时触发剧情），在 60 FPS 下可能出现移速过快或行为异常。
  - **即时化解办法**：如遇任何剧情触发、追逐战或机关动作异常，直接按 **`F1` 实时切回 `30 FPS`** 通过该桥段后再热切回 **`60 FPS`** 即可，全程无需重启或重开存档。

---

## 5. 技术实现与架构总览

| 核心模块 | 关键工程实现说明 |
|---|---|
| **静态重编译管线** | 独立生成器 `lasgen`（基于 `tools/gen.py`、Capstone + Unicorn + lz4）将 Switch AArch64 `ExeFS`（`main` / `sdk` / `subsdk0`）静态转译为 C 代码，再由随包内置的 **`Zig 0.17.0`（`zig cc` + `lld-link`）** 本机编译链接为原生 `lasgame_E74395F066FD8CCB.dll`；[`runtime/loader.c`](runtime/loader.c) 引入 `O(1)` FNV-1a 符号哈希表 `sym_map_build()`，将全镜像重定位耗时压缩至约 **`0.14s`**。 |
| **Vulkan 1.3 渲染与 64 位 VAMM 显存** | 支持基于 16 MiB Buffer Device Address（`BDA`）分块的 64 位稀疏 GPU 虚拟内存架构；为 `ALIAS_BASE` 区间接入 Windows `GetWriteWatch` 脏页追踪与持久顶点缓存（`vcache`）；实现预算感知的 **`64 MiB`** 瞬态环空闲 Chunk 主动回收（`ring_reclaim()`）；并在无快照保护的 VAMM 模式下自动关闭 `vk_gpu_overlap`，彻底根除 1 帧写覆盖竞态引发的画面闪烁与城堡阴影错乱。 |
| **Maxwell 着色器翻译与预编译体系** | 全作静态扫描覆盖 **`10,817 / 10,818`** 去重着色器（含 Compute `SUST.P` 分辨率缩放、`U32 ATOMS`、`TMML` / `0xdf58` 等关键指令，全作仅 `posteft.bfsha.zst` 中 1 条罕见指令 `0xdf02` 未实现）；静态链接 **`libzstd`（`1.5.7`）** 直接索引 `.bfsha.zst` / `.ptcl.zst`，开机在阻塞式动画进度界面内一次性预编译随仓 **748 条已验证管线变体**（含片头/视频/UI `DepthClamp` 管线，见 [`runtime/nvn/shader_variants.txt`](runtime/nvn/shader_variants.txt)）、本地 `cache/shader_seen.txt` 及**全游戏 449 个独立 Compute 着色器**（首次约 30–120 秒，落盘 `cache/vk_pipelines.bin` 后下次启动命中缓存大幅提速），并为运行期新遇图形变体提供高优先级编译队列。 |
| **关键系统服务 HLE** | 原生 Win32/POSIX `nn::os::Fiber` 纤程切换（[`runtime/hle/fiber.c`](runtime/hle/fiber.c)）；基于纯 LGPL FFmpeg 的内存流式 `movie::Extractor` 视频解码（[`runtime/hle/movie.c`](runtime/hle/movie.c)）；带 `audio_wait_drain_bounded()` 有界等待与断流自动重连的音频服务（[`runtime/services/audio.c`](runtime/services/audio.c)，彻底修复挂机息屏/音频终端休眠卡死）；多档位内部分辨率（`output_scale.c`）与五语 HiDPI ImGui 界面。 |

---

## 6. 从源码构建项目（Building from Source）

详尽编译环境与路径约定亦见 [`docs/BUILD-windows.md`](docs/BUILD-windows.md) 与 [`Makefile`](Makefile)。

### 构建环境准备（Windows MSYS2 UCRT64）
1. **MSYS2 UCRT64 工具链**：可运行 [`tools/setup_windows.ps1`](tools/setup_windows.ps1) 一键安装基础依赖（`make`、`mingw-w64-ucrt-x86_64-clang`、`lld`、`sdl3`、`ffmpeg`、`vulkan-devel`、`shaderc`、`spirv-tools`、`pkgconf`、`gdb`、`vulkan-memory-allocator`、`vulkan-validation-layers`、`nasm`），并补充安装静态链接 Zstd 所需的 **`mingw-w64-ucrt-x86_64-zstd`**（`make dist` 在未安装 `zip` 时会自动调用系统 `tar.exe` 完成打包）：
   ```bash
   pacman -S --needed --noconfirm mingw-w64-ucrt-x86_64-zstd
   ```
2. **Python 3.12 虚拟环境（`tools/venv`）**：使用 python.org 官方 CPython 3.12 创建 `tools/venv`，安装 `capstone==5.0.9`、`unicorn==2.1.4`、`lz4==4.4.5` 与打包工具 `pyinstaller==6.22.3`（用于生成独立 `lasgen`）。
3. **打包独立发行包额外依赖（仅运行 `make dist` 时需要）**：
   - `make deps-windows`：通过 [`tools/build_deps_windows.sh`](tools/build_deps_windows.sh) 从官方源码编译 **纯 LGPL FFmpeg 9.0.2** 至 `build/deps-win`；
   - `tools/fetch_zig.sh`：拉取并校验固定版本的 **Zig 0.17.0** 至 `build/zig`。

### 实际构建、打包与单测命令（在 MSYS2 UCRT64 Shell 中执行）

```bash
# 1. 编译开发版主程序 (build/OrigamiKingRecomp.exe)
make -j12 build/OrigamiKingRecomp.exe
# 开发期运行提示：若在普通命令行运行 build/OrigamiKingRecomp.exe，
# 需将 C:\msys64\ucrt64\bin 加入 PATH 以加载 SDL3 / shaderc / FFmpeg DLL；
# 支持 --game-dir <路径>、--play、--build-only 等参数。

# 2. 打包独立游戏代码生成器 (build/helper/lasgen/)
make gen-helper GEN_PY=tools/venv/Scripts/python.exe

# 3. 构建独立 Windows 免环境发行包
make deps-windows         # 首次准备：编译 LGPL FFmpeg 到 build/deps-win
tools/fetch_zig.sh        # 首次准备：下载校验 Zig 0.17.0 到 build/zig
make dist -j12            # 最终产物：build/dist/OrigamiKingRecomp-<version>-windows.zip

# 4. 运行核心宿主回归与着色器验证测试
python3 tools/test_pace.py
python3 tools/test_vulkan_overlay.py
bash tools/test_translate_ops.sh
bash tools/test_spirv_val.sh
```

其余 C 宿主边界单测可通过 `bash tools/run_c_tests.sh` 在 MSYS2 UCRT64 环境一键编译运行（涵盖 `tools/test_beta5_p0.c`、`tools/test_tegra_layout.c`、`tools/test_am_applet.c`、`tools/test_m4b_60fps.c`、`tools/test_m4a_scale.c`、`tools/test_m3a_interval.c`、`tools/test_fiber.c`、`tools/test_movie_extractor.c`）。

---

## 7. 已知局限、常见问题排查与反馈方式

### 公测版覆盖度与已知局限
- **当前实机覆盖进度**：序章、奇诺比奥镇、桃花公主城堡、地牢探索、捡锤子、神祇之手、早期普通战/机制、`.webm` 视频过场、挂机/音频断连自动恢复及 `30/60 FPS` 实时热切换均已完成实机测试；**中后期至通关全流程覆盖依赖公测玩家社区反馈**。
- **仅剩 1 条未译着色器指令**：`posteft.bfsha.zst` 中的冷门后处理指令 **`0xdf02`**（全作 `10,818` 个着色器中的最后 `1` 例）暂未翻译，若在后期未测场景命中将被跳过。
- **减号键（`-` / `Backspace`）电子说明书行为（`v0.1.0-beta.4+`）**：Switch 原版按下 `-` 会呼出系统内建 `OfflineWeb` 网页浏览器展示 HTML 攻略手册；当前运行时通过返回标准 `OfflineHtmlPageReturnValue`（`0x1010` 字节）安全完成闭环并返回游戏，不会触发闪退（系统 HTML 攻略网页界面本身暂不渲染）。
- **异步编译首见特效可能短暂缺帧**：默认 `Async` 异步模式下，首次遇到全新的全屏特效或角色材质时可能短暂闪白或延迟 1–2 帧显现；切回 `F1` 中的 **`Sync` 同步编译**即可消除。

### 常见问题排查与 Issue 反馈清单
- **日志与配置文件位置**：运行日志 `origamikingrecomp.log`（含最多 5 份轮转备份 `origamikingrecomp-backup-*.log`）生成于可执行程序同级目录；设置保存于数据目录下的 `origamiking.ini`。
- **无法识别游戏目录**：确认选择的是**已解包文件夹**且内部直接包含 `exefs/`（含 `v1.0.1` 的 `main` / `main.npdm`）与 `romfs/`，不要直接选择未解包的 `.nsp` / `.xci` 镜像文件。
- **AMD 显卡游戏画面全黑（仅 F1 菜单与声音正常）**：请先更新 AMD Adrenalin 官方驱动至最新版本。`v0.1.0-beta.2` 起已在 AMD Windows 默认关闭 `VK_EXT_vertex_input_dynamic_state`、修复 `host_import_ptr` 内存类型求交并补全非 64 KiB 对齐 VAMM 缓冲回退；若仍偶发异常，请随附包含启动期 `[vk] diag:` 汇总行的 `origamikingrecomp.log` 反馈（调试期亦可用 `LARECOMP_VK_DYN_VERTEX=1` 或 `LARECOMP_VK_VCACHE=0` 交叉对比）。
- **Linux 下通过 Wine / Proton 运行报 `manifest_create Unexpected`**：发行包内置 `zig.exe`（0.17.0）在 Wine/Proton 下创建编译缓存清单时会触发已知上游缺陷（**WineHQ Bug #59935**）。临时方案：① 在 Windows 电脑完成一次编译，将生成的 `lasgame_E74395F066FD8CCB.dll` 与 `lasgame_E74395F066FD8CCB.dll.id` 直接复制到游戏或数据目录免编译运行；② 或设置环境变量 `LARECOMP_CC` 指向兼容编译器；③ 亦可关注后续 `v0.2.0` 原生 Linux 发行版。
- **提交有效 Issue 请随附以下信息**：
  1. 复现问题当次生成的 **`origamikingrecomp.log`** 日志文件；
  2. 你的 **显卡型号与显存大小**（如 RTX 3050 4GB）；
  3. 当前生效的 **分辨率、帧率模式（30/60 FPS）、编译模式（Sync/Async）**；
  4. 问题发生的具体章节/场景位置，以及切换回 `30 FPS` 或 `Sync` 后是否复现。

---

## 8. 开源协议与第三方致谢

- **OrigamiKingRecomp 自研源码：** 采用 **MIT 协议**，详见 [`LICENSE`](LICENSE)。
- **第三方开源组件致谢：** 完整版本、上游地址与许可证全文见 [`THIRD_PARTY_LICENSES.md`](THIRD_PARTY_LICENSES.md)，核心依赖包括：
  - **SDL3**（`zlib License`）
  - **FFmpeg 9.0.2**（纯 `LGPLv2.1+` 构建，严格不含 `--enable-gpl` / `x264` / `x265`）
  - **Dear ImGui**（`MIT License`）
  - **Zstandard (`libzstd.a`)**（`BSD-3-Clause / GPL-2.0` 双协议）
  - **shaderc**（`Apache-2.0`）、**Vulkan Memory Allocator**（`MIT`）、**SMAA**（`MIT`）、**Ryujinx ASTC 与 AudioRenderer 参考实现**（`MIT`）
  - **Zig 0.17.0**（`MIT` / `Apache-2.0 with LLVM exceptions`）、**`lasgen`** 独立子进程组件（**Capstone** `BSD-3-Clause`、**Unicorn** `GPL-2.0`、**python-lz4** `BSD`、**PyInstaller**）以及 **Baloo 2 / DejaVu** 开源字体。
