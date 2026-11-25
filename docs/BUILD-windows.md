# Building OrigamiKingRecomp on Windows

## Prerequisites

- MSYS2 **UCRT64** (`clang`, `lld`, `make`, `windres`, `SDL3`, `shaderc`)
- Python 3.12 with `capstone==5.0.9`, `unicorn==2.1.4`, `lz4==4.4.5`
- Vulkan 1.3 capable GPU driver and AVX2-capable x86-64 CPU

## Build Main Executable

From an MSYS2 UCRT64 shell (or via `C:\msys64\usr\bin\bash.exe -lc 'export PATH=/ucrt64/bin:$PATH; ...'`):

```bash
make -j8
```

Output binary: `build/OrigamiKingRecomp.exe` (and `build/OrigamiKingRecomp.dll.a`, plus optional compatibility shim `build/lasrecomp.exe`).

## Runtime Configuration

- Settings file: `origamiking.ini`
- Logs: `origamikingrecomp.log` (with rotating `origamikingrecomp-backup-*.log`)
- Game files: provide an extracted directory containing `exefs/` and `romfs/` via the launcher UI or `--game-dir <path>`.
