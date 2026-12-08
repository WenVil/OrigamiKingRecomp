#!/bin/sh
# Host C regression suite for OrigamiKingRecomp (Windows MSYS2 UCRT64 / Linux / macOS).
# Compiles and runs all standalone runtime C unit tests into build/c_tests/.
set -e
cd "$(dirname "$0")/.."

CC=${CC:-clang}
OUT=build/c_tests
mkdir -p "$OUT"

UNAME=$(uname -s)
OSFLAGS=""
EXE=""
PLAT_SRC="runtime/platform/linux.c"
PLAT_LIBS="-lpthread -ldl"
case "$UNAME" in
    MINGW*|MSYS*|CYGWIN*|Windows_NT)
        OSFLAGS="-D_FILE_OFFSET_BITS=64 -D_POSIX_THREAD_SAFE_FUNCTIONS -D_CRT_RAND_S -DWIN32_LEAN_AND_MEAN -DNOMINMAX"
        EXE=".exe"
        PLAT_SRC="runtime/platform/windows.c"
        PLAT_LIBS="-lpsapi -ldbghelp -luser32 -lwinmm"
        ;;
    Darwin)
        PLAT_SRC="runtime/platform/macos.c"
        PLAT_LIBS="-lpthread -framework Foundation"
        ;;
esac

CFLAGS_COMMON="-O2 -Wall -Wno-unused-function -finput-charset=UTF-8 -fexec-charset=UTF-8 -Iruntime -Iruntime/nvn $OSFLAGS"

echo "[1/11] test_beta5_p0"
$CC $CFLAGS_COMMON tools/test_beta5_p0.c runtime/nvn/vulkan/textures.c runtime/nvn/objects.c \
    runtime/nvn/tegra.c runtime/nvn/formats.c -lpthread -lm -o "$OUT/test_beta5_p0$EXE"
"$OUT/test_beta5_p0$EXE"

echo "[2/11] test_tegra_layout"
$CC $CFLAGS_COMMON tools/test_tegra_layout.c runtime/nvn/objects.c runtime/nvn/tegra.c runtime/nvn/formats.c \
    -l:libzstd.a -lm -o "$OUT/test_tegra_layout$EXE"
if [ -n "${OK_ROMFS_DIR:-}" ]; then
    "$OUT/test_tegra_layout$EXE" "$OK_ROMFS_DIR"
else
    "$OUT/test_tegra_layout$EXE"
fi

echo "[3/11] test_am_applet"
$CC $CFLAGS_COMMON tools/test_am_applet.c runtime/services/am.c -lpthread -lm -o "$OUT/test_am_applet$EXE"
"$OUT/test_am_applet$EXE"

echo "[4/11] test_m4b_60fps"
$CC $CFLAGS_COMMON tools/test_m4b_60fps.c runtime/hle/ok_fps.c runtime/settings.c runtime/cosmetic_colour.c \
    runtime/game_addresses.c -lSDL3 -lm -o "$OUT/test_m4b_60fps$EXE"
"$OUT/test_m4b_60fps$EXE" "$OUT/m4b_test.ini"

echo "[5/11] test_m4a_scale"
$CC $CFLAGS_COMMON tools/test_m4a_scale.c runtime/settings.c runtime/cosmetic_colour.c \
    runtime/nvn/output_scale.c -lSDL3 -lm -o "$OUT/test_m4a_scale$EXE"
"$OUT/test_m4a_scale$EXE" "$OUT/m4a_test.ini"

echo "[6/11] test_m3a_interval"
$CC $CFLAGS_COMMON tools/test_m3a_interval.c -lm -o "$OUT/test_m3a_interval$EXE"
"$OUT/test_m3a_interval$EXE"

echo "[7/11] test_fiber"
$CC $CFLAGS_COMMON tools/test_fiber.c "$PLAT_SRC" $PLAT_LIBS -lm -o "$OUT/test_fiber$EXE"
"$OUT/test_fiber$EXE"

echo "[8/11] test_movie_extractor"
rm -rf "$OUT/movie_tmp"
mkdir -p "$OUT/movie_tmp"
$CC $CFLAGS_COMMON tools/test_movie_extractor.c -lavformat -lavcodec -lavutil -lswscale -lpthread -lm \
    -o "$OUT/test_movie_extractor$EXE"
"$OUT/test_movie_extractor$EXE" "$OUT/movie_tmp"

echo "[9/11] test_condvar"
$CC $CFLAGS_COMMON tools/test_condvar.c -lpthread -lm -o "$OUT/test_condvar$EXE"
"$OUT/test_condvar$EXE"

echo "[10/11] test_kernel_sched"
$CC $CFLAGS_COMMON tools/test_kernel_sched.c "$PLAT_SRC" $PLAT_LIBS -lpthread -lm -o "$OUT/test_kernel_sched$EXE"
"$OUT/test_kernel_sched$EXE"
case "$UNAME" in
    MINGW*|MSYS*|CYGWIN*|Windows_NT)
        LARECOMP_PCORE=0 "$OUT/test_kernel_sched$EXE" --check-pcore-off
        ;;
esac

echo "[11/11] test_aoc_and_heaps"
$CC $CFLAGS_COMMON tools/test_aoc_and_heaps.c runtime/services/misc.c runtime/hle/heaps.c -lpthread -lm -o "$OUT/test_aoc_and_heaps$EXE"
"$OUT/test_aoc_and_heaps$EXE"

echo "PASS: all 11 host C regression suites passed"
