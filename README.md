# OrigamiKingRecomp

Windows PC static recompilation framework for **Paper Mario: The Origami King** (Nintendo Switch), derived from [`13SentinelsRecomp`](https://github.com/WenVil/13SentinelsRecomp) and upstream [`peiikai/LASRecomp`](https://github.com/peiikai/LASRecomp).

> **Notice:** This repository contains **no** copyrighted game code, NSO binaries, RomFS assets, firmware, saves, or decryption keys. You must supply your own legally dumped Nintendo Switch copy (`exefs/` and `romfs/`).

## Status

- Current version: `v0.1.0-dev` (bootstrap framework)
- Generic Switch multi-module lifting (`main`, `sdk`, `subsdk*`) via Route A (`tools/gen.py`)
- Vulkan renderer (`runtime/nvn/`), HLE kernel/services (`runtime/hle/`, `runtime/services/`), 5-language HiDPI launcher UI (`runtime/ui/`)

## Building on Windows

See [docs/BUILD-windows.md](docs/BUILD-windows.md).

## License

MIT License — see [LICENSE](LICENSE) and [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md).
