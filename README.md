[English](README.md) | [简体中文](README_zh.md)

# OrigamiKingRecomp

<a href="https://recomplauncher.com/game/origamikingrecomp"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

Windows PC static recompilation port of **Paper Mario: The Origami King** (Nintendo Switch) with a native x86-64 / Vulkan 1.3 runtime, derived from [`13SentinelsRecomp`](https://github.com/WenVil/13SentinelsRecomp) and upstream [`peiikai/LASRecomp`](https://github.com/peiikai/LASRecomp).

---

## 1. Overview, Public Beta Status & Legal Notice

- **Release Stage:** **`v0.1.0-beta.6` (Public Beta)** — Windows x86-64 / Vulkan native static recompilation.
  - **What's New in `v0.1.0-beta.6`:**
    - **Horizon OS Core Affinity, Priority Scheduling & Condvar Specification:** Parsed actual `main.npdm` `AllowedCoreMask` (`0x7`) / `DefaultCore` (`0`) for `svcGetInfo(0)`, mapped Horizon Cores 0–2 onto distinct P-core logical processors with serialized Core-0 guest execution and render CPU sets off Core 0, and fixed timed condition-variable `WAIT_MUTEX` handoff to resolve long-session AngelScript GC/script concurrency races (`runtime/kernel.c`, `runtime/main.c`, `runtime/platform/windows.c`).
    - **Descriptor Pool, Dynamic Hash Table & Non-Zelda Hardening:** Fixed concurrent descriptor-pool double-free/UAF under async `rqueue` with O(1) `DescPoolReg` slot reuse, upgraded `prog_tab`/`pipe_tab`/`g_cs_tab` to dynamically resizing open-addressing hash tables (`PtrHashTab`), and removed Zelda-specific `4x` heap scaling / hardcoded AOC base ID leakage (`runtime/nvn/objects.c`, `runtime/nvn/vulkan/exec_p0.h`, `runtime/hle/heaps.c`, `runtime/services/misc.c`).
    - **`TexBackend` VRAM Budget LRU Eviction & `views_forget` / `vc_tab` Optimization:** Added `VK_EXT_memory_budget`-aware dynamic texture soft caps with safe frame-boundary LRU eviction of cold CPU-uploaded textures (preserving all GPU-written targets and active-frame textures, transparent on-demand re-upload, and render-thread VAMM unmap sweeping) plus VMA `blockCount` & texture stats in `[vk] memory`; optimized `views_forget()` to O(k) intrusive lists with conditional `vk_view_gen++`, and fixed `vc_tab` tombstone probe chains with O(1) LRU eviction & submit-boundary reclaim (`GAMELIB_ID` unchanged — existing `lasgame_*.dll` files remain valid without recompilation).
- **Supported Game Version:** **v1.0.1 only**
  - Title ID: `0100A3900C3E2000`
  - `exefs/main` Build ID: `E74395F066FD8CCB51EC17B39B3DA2C8CF520089` (short prefix: `E74395F066FD8CCB`)
  - Unsupported versions are detected and rejected cleanly during validation.

> **Legal & Copyright Notice:**  
> This repository and its releases contain **NO** copyrighted Nintendo Switch game code, NSO binaries, RomFS assets, firmware, decryption keys (`prod.keys`), saves, or pre-compiled game DLLs (`lasgame_*.dll`).  
> You must supply your own legally dumped copy pre-extracted into a folder containing **`exefs/`** and **`romfs/`**. The standalone release `.zip` intentionally omits `.nsp`/`.xci` extractors (`nx_extract.exe`) so players do not need to install the `.NET 9.0` runtime.

---

## 2. Quick Start & Recommended Settings

### System Requirements
- **OS:** Windows 10 / 11 (64-bit)
- **CPU:** x86-64 with **AVX2** support (`-march=x86-64-v3`, verified at startup)
- **GPU:** Vulkan **1.3** capable graphics card and up-to-date driver (`vulkan-1.dll`)

### First-Time Player Setup (`OrigamiKingRecomp-v0.1.0-beta.6-windows.zip`)
1. **Extract** `OrigamiKingRecomp-v0.1.0-beta.6-windows.zip` to a writable directory without non-ASCII characters and outside Windows protected system folders (e.g., avoid `Program Files`).
2. **Launch** `OrigamiKingRecomp.exe` directly *(no MSYS2, Python, Clang, or external compiler required — frozen `lasgen/` and slimmed `zig/` are bundled; also compatible with RecompLauncher via [`recomplauncher.json`](recomplauncher.json))*.
3. **Select your game folder** containing the pre-extracted `exefs/` and `romfs/` subdirectories.
4. **Wait for one-time local static recompilation** to generate and compile `lasgame_E74395F066FD8CCB.dll` on your machine.
5. **First-Launch Shader Cache Compilation & Play:** On a cold shader cache, an animated **Shader Cache Compilation** progress screen precompiles all **748 shipped graphics/compute variants + all 449 unique Compute shaders** (typically **~30–120 seconds**, one-time only, depending on CPU/GPU) and saves `cache/vk_pipelines.bin` before gameplay and audio start (preventing black-screen audio playback and mid-game compute stutters); subsequent launches hit the disk cache and enter the game rapidly. Press **`F1`** anytime to customize video, audio, and control settings.

### GPU Tier & Visual Settings Recommendations (`F1 -> Display`)

*(Docked base resolution: `1600×900` 3D, `1920×1080` UI)*

| GPU VRAM Tier | Recommended Render Scale | Upscaler | Shader Compilation | Anti-Aliasing | Notes |
|---|---|---|---|---|---|
| **4 GB VRAM** *(e.g. RTX 3050 Laptop)* | **`1.0x`** (`900p` 3D) or **`1.2x`** (True `1080p` 3D · sweet spot) | **`Bilinear`** *(default)* | **`Async`** *(default)* | Off or **`SMAA`** | **Avoid `2.0x` (4K UI)** on 4 GB cards to prevent WDDM VRAM paging hitches |
| **6 GB VRAM** | **`1.2x`** (`1080p`) or **`1.5x`** (`1350p` 3D) | **`Bilinear`** or `AMD FSR 1` | **`Async`** *(default)* | **`SMAA`** | Balanced sharpness and headroom |
| **8 GB+ VRAM** | **`1.5x`** (`1350p`) or **`2.0x`** (`1800p` 3D / `4K` UI) | **`Bilinear`** *(or `AMD FSR 1` if upscaling)* | **`Async`** *(or `Sync`)* | **`SMAA`** | Maximum clarity for 1440p / 4K displays |

- **About Upscaling Filters:** OrigamiKingRecomp defaults to clean **`Bilinear`** scaling (`Auto` resolves to `Bilinear`) so high-frequency paper-craft fibers and creases are not over-sharpened into visual grain. If you scale up from a lower render resolution and prefer extra crispness, you can manually select the tuned **`AMD FSR 1`** (`RCAS 0.9` stops) and/or **`SMAA`** in `F1`.

---

## 3. Controls, Hotkeys & Motion-Off Guide

> **IMPORTANT — Playing 1,000-Fold Arms (Without Gyro):**  
> Keyboards and non-Switch controllers (such as Xbox pads) do not send Switch Joy-Con gyro telemetry. Once loaded into the game:  
> **Press `Enter` (`+` Plus) -> `E` (`R`)** to open in-game **Settings**, and switch **Motion Controls** to **Off** so all 1,000-Fold Arms / Vellumental aiming uses the Left Stick (`WASD` / analog stick) cleanly.

### Global Hotkeys *(Remappable in `F1 -> Controls`)*

| Default Key | Controller Equivalent | Action |
|---|---|---|
| **`F1`** | **`Minus + Plus`** or **`Guide / Home`** | Open / close in-game Settings overlay (`origamiking.ini`) |
| **`F2`** | — | Cycle performance HUD (`Off` -> `FPS` -> `Detailed`) |
| **`F3`** | — | Cycle fast-forward multiplier (`1x` -> `2x` -> `3x`; mutes audio while active) |
| **`F11`** / **`Alt+Enter`** | — | Toggle Borderless Fullscreen / Windowed |

### Default Keyboard Mapping *(Verified from [`runtime/hle/bindings.c`](runtime/hle/bindings.c))*

| Switch Input | Default Keyboard Key | Notes |
|---|---|---|
| **Left Stick** (Move / Aim) | **`W` / `S` / `A` / `D`** | Up / Down / Left / Right |
| **Right Stick** (Camera) | **`Numpad 8` / `5` / `4` / `6`** | Customizable to mouse or other keys in `F1` |
| **D-Pad** | **`Arrow Up` / `Down` / `Left` / `Right`** | — |
| **Face Buttons (`A / B / X / Y`)** | **`J` / `K` / `L` / `I`** | — |
| **Shoulders (`L / R`)** | **`Q` / `E`** | In-game menu tab switching, etc. |
| **Triggers (`ZL / ZR`)** | **`1` / `3`** | — |
| **Stick Press (`L3 / R3`)** | **`F` / `R`** | — |
| **System (`Plus + / Minus -`)** | **`Enter` / `Backspace`** | Pause menu / map & hints |

- **Controllers & Custom Rebinding:** Xbox, PlayStation, Nintendo Pro, and generic SDL3 controllers work plug-and-play (defaulting to **Nintendo Physical** `A↔B, X↔Y` face positions, with a one-click **Xbox Letter** toggle). Every keyboard key, controller button, hotkey, mouse button (Left/Right/Middle/X1/X2), and scroll wheel direction can be rebound live in **`F1 -> Controls`**.

### Shader Compilation Modes (`F1 -> Display`)

| Mode | Behavior | Recommended Use |
|---|---|---|
| **`Async` *(Default · Recommended)*** | Startup precompilation finishes and caches all 748 shipped variants + all 449 unique Compute shaders before launch; newly discovered mid-game graphics variants compile on high-priority worker threads without blocking rendering | Smooth frame pacing with no compute hitches or micro-stutters; brand-new unseen graphics variants may appear **1–3 frames later** on first encounter |
| **`Sync`** | Rendering waits for unseen graphics pipelines to finish compiling before submitting draws | Zero 1–3 frame pop-in or missing-effect flash, at the cost of brief hitches when encountering unseen shaders for the first time |

---

## 4. Experimental 60 FPS Mode

- **Live Hot-Toggle:** Starts at native **`30 FPS`** by default. Open **`F1 -> Display -> Frame Rate Limit`** and switch between **`30 FPS (Native · Default)`** and **`60 FPS (Experimental)`** live at any time **without restarting the game**.
- **How It Works ([`runtime/hle/ok_fps.c`](runtime/hle/ok_fps.c)):** Uses a pure-runtime HLE override on `FrameController::Tick` (`sead::IDelegate` indirect dispatch) to relax the dynamic frame-step lower clamp from `[2, 4]` to **`[1, 4]`** while keeping `root_rate = 1.0f` unchanged (preventing double speed halving and preventing slow motion when frames drop). Simultaneously updates `RenderManager` `PresentInterval` (`2` <-> `1`) and **automatically falls back to `30 FPS` during `.webm` cutscenes** to preserve movie VSync cadence.
- **Known Experimental Side Effects:**
  1. **Faster 2D / UI Timing:** Some 2D menu transitions and frame-counted cutscene animations play faster than native 30 FPS.
  2. **Tighter Action Commands:** Battle timed-stomp / hammer reaction windows feel slightly tighter at 60 Hz.
  3. **Mid/Late Frame-Counted Scripts:** Some mid/late-game sequences bound to 30 FPS step counters (certain puzzles, chases, or timed triggers) may run too fast or trigger unexpectedly.
  - **Instant Workaround:** If any event or QTE behaves oddly, press **`F1`**, switch back to **`30 FPS`** on the spot (no restart needed), clear that segment, and toggle **`60 FPS`** back on afterward.

---

## 5. Technical Architecture Overview

| Subsystem | Key Engineering Highlights |
|---|---|
| **Static Recompilation Pipeline** | `lasgen` (frozen PyInstaller wrapper over `tools/gen.py`, Capstone + Unicorn + lz4) lifts Switch AArch64 `ExeFS` (`main`, `sdk`, `subsdk0`) to portable C, compiled locally by bundled **`Zig 0.17.0` (`zig cc` + `lld-link`)** into `lasgame_E74395F066FD8CCB.dll`. [`runtime/loader.c`](runtime/loader.c) replaces linear symbol scans with an `O(1)` FNV-1a hash map (`sym_map_build()`), reducing startup relocation time from >20s to **`~0.14s`**. |
| **Vulkan 1.3 & 64-bit VAMM Memory** | Maps 64-bit sparse Switch GPU virtual memory via 16 MiB Buffer Device Address (`BDA`) chunks over `ALIAS_BASE`; enables Windows `GetWriteWatch` dirty-page tracking on `ALIAS_BASE` for persistent vertex caching (`vcache`); enforces budget-aware **`64 MiB`** transient ring reclamation (`ring_reclaim()`); disables unprotected VAMM `vk_gpu_overlap` to prevent 1-frame CPU/GPU races causing flickering and castle shadow glitches. |
| **Maxwell Shader Translator & Pre-warming** | Full offline game sweep covers **`10,817 / 10,818`** unique Maxwell shaders (including compute `SUST.P` resolution scaling, `U32 ATOMS`, and `TMML` / `0xdf58`; only 1 rare instruction `0xdf02` in `posteft.bfsha.zst` remains untranslated). Statically linked **`libzstd` (`1.5.7`)** indexes `.bfsha.zst` / `.ptcl.zst` archives at boot to precompile all **748 pre-verified shader variants** shipped in [`runtime/nvn/shader_variants.txt`](runtime/nvn/shader_variants.txt) (including opening/movie/UI `DepthClamp` pipelines), local `cache/shader_seen.txt`, and **all 449 unique Compute shaders** inside a blocking animated progress screen (~30–120s on first launch; fast disk-cache reload afterward) until `cache/vk_pipelines.bin` is saved, plus high-priority runtime worker lanes for mid-game graphics variants. |
| **System Services HLE** | Native Win32/POSIX `nn::os::Fiber` coroutine switching ([`runtime/hle/fiber.c`](runtime/hle/fiber.c)), LGPL FFmpeg in-memory `movie::Extractor` for VP9/Vorbis `.webm` video playback ([`runtime/hle/movie.c`](runtime/hle/movie.c)), bounded audio drain with sleep/device-disconnect auto-reconnect (`audio_wait_drain_bounded()` in [`runtime/services/audio.c`](runtime/services/audio.c)), fine render presets (`output_scale.c`), and 5-language HiDPI ImGui UI. |

---

## 6. Building from Source (Windows)

See also [`docs/BUILD-windows.md`](docs/BUILD-windows.md) and [`Makefile`](Makefile).

### Prerequisites
1. **MSYS2 UCRT64 Toolchain:** Install via [`tools/setup_windows.ps1`](tools/setup_windows.ps1) (installs MSYS2 UCRT64 `make`, `clang`, `lld`, `sdl3`, `ffmpeg`, `vulkan-devel`, `shaderc`, `spirv-tools`, `pkgconf`, `gdb`, `vulkan-memory-allocator`, `vulkan-validation-layers`, `nasm`), and ensure **`mingw-w64-ucrt-x86_64-zstd`** (required for `-l:libzstd.a`) is installed (`make dist` uses `zip` or built-in Windows `tar.exe` automatically):
   ```bash
   pacman -S --needed --noconfirm mingw-w64-ucrt-x86_64-zstd
   ```
2. **Python 3.12 (`tools/venv`):** Use python.org CPython 3.12 (as configured by `tools/setup_windows.ps1`) with `capstone==5.0.9`, `unicorn==2.1.4`, `lz4==4.4.5`, and `pyinstaller==6.22.3` (needed for `make gen-helper`).
3. **Additional Release Packaging Prerequisites (only needed for `make dist`):**
   - `make deps-windows` — compiles unmodified official **FFmpeg 9.0.2** in LGPL-only mode into `build/deps-win` via [`tools/build_deps_windows.sh`](tools/build_deps_windows.sh);
   - `tools/fetch_zig.sh` — fetches & verifies pinned **Zig 0.17.0** into `build/zig`.

### Build, Package & Test Commands *(MSYS2 UCRT64 Shell)*

```bash
# 1. Build the development executable (build/OrigamiKingRecomp.exe)
make -j12 build/OrigamiKingRecomp.exe
# Note: When launching the non-dist dev .exe outside the MSYS2 shell, ensure
# C:\msys64\ucrt64\bin is on PATH so SDL3 / shaderc / FFmpeg DLLs resolve.
# Useful CLI flags: --game-dir <path>, --play, --build-only

# 2. Freeze the standalone AArch64 code lifter helper (build/helper/lasgen/)
make gen-helper GEN_PY=tools/venv/Scripts/python.exe

# 3. Build the self-contained Windows release archive
make deps-windows         # one-time LGPL FFmpeg build -> build/deps-win
tools/fetch_zig.sh        # one-time Zig 0.17.0 fetch -> build/zig
make dist -j12            # output: build/dist/OrigamiKingRecomp-<version>-windows.zip

# 4. Run core host regression & shader validation suites
python3 tools/test_pace.py
python3 tools/test_vulkan_overlay.py
bash tools/test_translate_ops.sh
bash tools/test_spirv_val.sh
```

Standalone host C unit tests can be run together via `bash tools/run_c_tests.sh` (`tools/test_beta5_p0.c`, `tools/test_tegra_layout.c`, `tools/test_am_applet.c`, `tools/test_m4b_60fps.c`, `tools/test_m4a_scale.c`, `tools/test_m3a_interval.c`, `tools/test_fiber.c`, `tools/test_movie_extractor.c`) in MSYS2 UCRT64 against their corresponding `runtime/` modules.

---

## 7. Known Limitations, Troubleshooting & Bug Reports

### Playtest Coverage & Known Issues
- **Verified Scope:** Prologue, Toad Town, Peach's Castle, early dungeons/overworld areas, Hammer acquisition, 1,000-Fold Arms, early combat encounters, `.webm` cutscenes, sleep/audio device disconnect recovery, and live `30/60 FPS` switching have been verified. **Full mid-to-late-game playthrough coverage depends on Public Beta community testing.**
- **1 Remaining Shader Opcode:** Rare post-effect instruction **`0xdf02`** (`posteft.bfsha.zst`, `1` out of `10,818` shaders) is not yet implemented and will be skipped if triggered in an unseen late scene.
- **Minus (`-` / `Backspace`) Adventure Guide (`v0.1.0-beta.4+`):** On Switch, `-` opens the OS `OfflineWeb` HTML manual applet; the runtime returns a valid closed `OfflineHtmlPageReturnValue` (`0x1010` bytes) so pressing `-` safely returns to gameplay without crashing (note: the Switch HTML manual viewer itself is not rendered).
- **Brief Async First-Encounter Pop-in:** Under default `Async` compilation, brand-new full-screen effects or unseen models may pop in or flash briefly for 1–2 frames on first sight; switch to **`Sync`** in `F1 -> Display` if you prefer complete first frames.

### Troubleshooting Quick Checks
- **Runtime Log & Settings Files:** `origamikingrecomp.log` (plus up to 5 rotating `origamikingrecomp-backup-*.log`) is written next to `OrigamiKingRecomp.exe`; settings are saved to `origamiking.ini` in the data folder.
- **Startup Refuses Game Files:** Confirm your chosen folder directly contains `exefs/` (with `main` / `main.npdm` for **v1.0.1**) and `romfs/`, rather than an unextracted `.nsp` / `.xci` archive.
- **AMD GPU Black Screen (`F1` Menu & Audio Work, Game Picture Black):** Update to the latest AMD Adrenalin Vulkan drivers. In `v0.1.0-beta.2+`, `VK_EXT_vertex_input_dynamic_state` is disabled by default on AMD Windows, `host_import_ptr` memory type intersection is fixed, and sub-64 KiB VAMM regions fall back safely. If you still see a black game view, attach `origamikingrecomp.log` (including the `[vk] diag:` startup line); you can also test setting `LARECOMP_VK_DYN_VERTEX=1` or `LARECOMP_VK_VCACHE=0`.
- **Wine / Proton `zig.exe cc` Build Error (`manifest_create Unexpected`):** Bundled `zig.exe` 0.17.0 can fail cache manifest creation under Wine/Proton (**WineHQ Bug #59935**). Workarounds: compile once on a Windows machine and copy the generated `lasgame_E74395F066FD8CCB.dll` + `lasgame_E74395F066FD8CCB.dll.id` into your game or data folder, point `LARECOMP_CC` to a compatible Windows compiler, or wait for the native Linux release (`v0.2.0`).
- **How to Report a Bug Effectively:** Please attach:
  1. `origamikingrecomp.log` from the session where the issue occurred,
  2. Your GPU model and VRAM capacity (e.g., 4 GB / 8 GB),
  3. Your active settings (`resolution`, `fps_mode`, `Sync` vs `Async`), and
  4. The exact chapter/location and whether switching to `30 FPS` or `Sync` changes the behavior.

---

## 8. License & Third-Party Acknowledgments

- **OrigamiKingRecomp Source Code:** **MIT License** — see [`LICENSE`](LICENSE).
- **Third-Party Open-Source Components:** See [`THIRD_PARTY_LICENSES.md`](THIRD_PARTY_LICENSES.md) for complete attributions and license texts, including:
  - **SDL3** (`zlib License`)
  - **FFmpeg 9.0.2** (`LGPLv2.1+` only, built without `--enable-gpl` / `x264` / `x265`)
  - **Dear ImGui** (`MIT License`)
  - **Zstandard (`libzstd.a`)** (`BSD-3-Clause / GPL-2.0` dual license)
  - **shaderc** (`Apache-2.0`), **Vulkan Memory Allocator** (`MIT`), **SMAA** (`MIT`), **Ryujinx ASTC & AudioRenderer reference** (`MIT`)
  - **Zig 0.17.0** (`MIT` / `Apache-2.0 with LLVM exceptions`), **lasgen** subprocess components (**Capstone** `BSD-3-Clause`, **Unicorn** `GPL-2.0`, **python-lz4** `BSD`, **PyInstaller**), and **Baloo 2 / DejaVu** fonts (`SIL OFL 1.1` / Public Domain).
