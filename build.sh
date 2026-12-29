#!/usr/bin/env bash
# Makes the folder that players download, on Ubuntu 24.04 or its WSL. Nothing of the game is needed, and nothing of it
# ends up in there: each player's PC makes that part from their own disc image when they press "Instalar".
#   ./build.sh                         everything; what is already done is not repeated
#   REPOSITORY=owner/name ./build.sh   the menu then tells when that GitHub project has a newer release
set -euo pipefail
cd "$(dirname "$0")"
ROOT=$PWD
SRC=$ROOT/third_party/PS2Recomp
RT=$SRC/ps2xRuntime
BUILD=$ROOT/build

for tool in clang clang++ ld.lld x86_64-w64-mingw32-windres cmake ninja python3 git zip unzip; do
    command -v "$tool" >/dev/null || { echo "Falta / missing: $tool
  sudo apt install clang lld llvm mingw-w64 g++-mingw-w64-x86-64-posix cmake ninja-build python3 python3-pip git zip unzip"; exit 1; }
done
mkdir -p "$BUILD" "$RT/src/runner"

echo "== 1. The compiler that goes with it (zig 0.13.0, for Windows)"
if [ ! -f "$BUILD/zig/ziglang/zig.exe" ]; then
    python3 -m pip download --quiet --no-deps --only-binary=:all: --platform win_amd64 -d "$BUILD/zig" ziglang==0.13.0
    unzip -q -o "$BUILD"/zig/ziglang-*.whl ziglang/zig.exe ziglang/LICENSE -d "$BUILD/zig"
fi

echo "== 2. The program"
for f in overrides/*.cpp; do cmp -s "$f" "$RT/src/runner/$(basename "$f")" || cp "$f" "$RT/src/runner/"; done
clang++ --target=x86_64-w64-mingw32 -O2 -c tools/once_shim.cpp -o "$BUILD/once_shim.o"
LINK="$BUILD/once_shim.o -fuse-ld=lld -static -Wl,--allow-multiple-definition -Wl,--stack,16777216"
PROFILE="-fprofile-use=$ROOT/config/br4.profdata -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date"
cmake -S "$SRC" -B "$BUILD/windows" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_TOOLCHAIN_FILE="$ROOT/tools/windows.cmake" \
    -DCMAKE_C_FLAGS=-march=x86-64-v3 -DCMAKE_CXX_FLAGS="-march=x86-64-v3 $PROFILE" -DCMAKE_EXE_LINKER_FLAGS="$LINK" \
    -DPS2X_GAME_MODULE=ON -DPS2X_KIT_CONFIG="$ROOT/config/br4_auto.toml" -DPS2X_KIT_VU1_ENTRIES="$ROOT/config/vu1_entries.txt" \
    -DPS2X_KIT_IMPORTS="$ROOT/config/imports.txt" -DPS2X_KIT_PROFILE="$ROOT/config/br4.profdata" \
    -DPS2X_BUILD_RECOMP=OFF -DPS2X_BUILD_ANALYZER=OFF -DPS2X_BUILD_STUDIO=OFF -DPS2X_BUILD_TEST=OFF -DGRANITE_VULKAN_DXGI_INTEROP=OFF \
    -DPS2X_ENABLE_AGRESSIVE_LOGS=OFF -DPS2X_ENABLE_LTO=OFF -DPS2X_REPOSITORY="${REPOSITORY:-}" >"$BUILD/configure.log" 2>&1 || { tail -30 "$BUILD/configure.log"; exit 1; }
cmake --build "$BUILD/windows" --target ps2EntryRunner

echo "== 3. What prepares the game on each PC"
cmake -S "$SRC" -B "$BUILD/prepare" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_TOOLCHAIN_FILE="$ROOT/tools/windows.cmake" -DCMAKE_EXE_LINKER_FLAGS="$LINK" \
    -DPS2X_BUILD_PREPARE=ON -DPS2X_BUILD_RUNTIME=OFF -DPS2X_BUILD_ANALYZER=OFF -DPS2X_BUILD_STUDIO=OFF -DPS2X_BUILD_TEST=OFF -DPS2X_ENABLE_LTO=OFF >"$BUILD/configure2.log" 2>&1 || { tail -30 "$BUILD/configure2.log"; exit 1; }
cmake --build "$BUILD/prepare" --target preparar

echo "== 4. The folder to publish"
STRIP=$(command -v llvm-strip || ls /usr/bin/llvm-strip-* | head -1)
OUT=$ROOT/dist/BloodyRoar4
rm -rf "$ROOT/dist" && mkdir -p "$OUT/compilar" "$OUT/licencias"
"$STRIP" -o "$OUT/BloodyRoar4.exe" "$BUILD/windows/ps2xRuntime/ps2EntryRunner.exe"
"$STRIP" -o "$OUT/compilar/preparar.exe" "$BUILD/prepare/ps2xPrepare/preparar.exe"
cp "$BUILD"/windows/kit/* "$BUILD/zig/ziglang/zig.exe" "$OUT/compilar/"
find "$BUILD/windows" -path '*ffmpeg*/bin/*.dll' -exec cp -u {} "$OUT/" \;
cp tools/LEEME.txt "$OUT/"
cp LICENSE "$OUT/licencias/GPL-3.0.txt"
cp licencias/* "$OUT/licencias/"
cp "$BUILD/zig/ziglang/LICENSE" "$OUT/licencias/zig.txt"
cp "$RT/src/lib/gs/model/LICENSE-real-esrgan.txt" "$OUT/licencias/real-esrgan.txt"
cp "$RT/src/launcher/OFL.txt" "$OUT/licencias/saira-OFL.txt"
(cd "$ROOT/dist" && zip -q -9 -r BloodyRoar4.zip BloodyRoar4)
echo "Listo / done: dist/BloodyRoar4.zip"
