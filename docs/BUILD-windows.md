# Building OrigamiKingRecomp on Windows

## Prerequisites

1. **MSYS2 UCRT64 Toolchain** (can be bootstrapped via [`tools/setup_windows.ps1`](../tools/setup_windows.ps1)):
   - Base packages: `make`, `mingw-w64-ucrt-x86_64-clang`, `mingw-w64-ucrt-x86_64-lld`, `mingw-w64-ucrt-x86_64-sdl3`, `mingw-w64-ucrt-x86_64-ffmpeg`, `mingw-w64-ucrt-x86_64-vulkan-devel`, `mingw-w64-ucrt-x86_64-shaderc`, `mingw-w64-ucrt-x86_64-spirv-tools`, `mingw-w64-ucrt-x86_64-pkgconf`, `mingw-w64-ucrt-x86_64-gdb`, `mingw-w64-ucrt-x86_64-vulkan-memory-allocator`, `mingw-w64-ucrt-x86_64-vulkan-validation-layers`, `mingw-w64-ucrt-x86_64-nasm`
   - Static Zstandard decompression (for `.bfsha.zst` / `.ptcl.zst` shader preparation): `mingw-w64-ucrt-x86_64-zstd` (`make dist` automatically uses `zip` if installed or Windows built-in `tar.exe`)
2. **Python 3.12 (`tools/venv`)**:
   - Python.org CPython 3.12 virtual environment at `tools/venv/` with `capstone==5.0.9`, `unicorn==2.1.4`, `lz4==4.4.5` (and `pyinstaller==6.22.3` if freezing `lasgen` via `make gen-helper`).
3. **Hardware / Driver Requirements**:
   - Windows 10/11 (64-bit), AVX2-capable x86-64 CPU (`-march=x86-64-v3`), and a Vulkan 1.3 capable GPU driver.

## Build Development Executable

From an **MSYS2 UCRT64** shell inside the repository root:

```bash
make -j12 build/OrigamiKingRecomp.exe
```

Output binaries: `build/OrigamiKingRecomp.exe` and `build/OrigamiKingRecomp.dll.a` (or `build/lasrecomp.exe` compatibility shim via default `make`).

> **Running dev builds outside MSYS2:** Put `C:\msys64\ucrt64\bin` first on `PATH` so SDL3, shaderc, and FFmpeg DLLs resolve.

## Build Standalone Release Distribution (`make dist`)

```bash
# 1. Build LGPLv2.1+-only FFmpeg 9.0.2 into build/deps-win/ (one-time)
make deps-windows

# 2. Fetch and verify pinned Zig 0.17.0 into build/zig/ (one-time)
tools/fetch_zig.sh

# 3. Freeze standalone AArch64 lifter helper into build/helper/lasgen/
make gen-helper GEN_PY=tools/venv/Scripts/python.exe

# 4. Build release exe + slimmed Zig runtime + standalone .zip
make dist -j12
```

Output archive: `build/dist/OrigamiKingRecomp-<version>-windows.zip`.

## Runtime Configuration

- **Settings file:** `origamiking.ini`
- **Logs:** `origamikingrecomp.log` (with up to 5 rotating `origamikingrecomp-backup-*.log` files)
- **Game files:** Supply an already-extracted directory containing `exefs/` (`v1.0.1`, Build ID `E74395F066FD8CCB`) and `romfs/` via the launcher UI or `--game-dir <path>`.
