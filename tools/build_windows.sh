#!/bin/sh
# Cross-build the Windows (x64) runner on Linux with MinGW-w64 and package it.
#   usage: sh tools/build_windows.sh <workdir>        (MEGRECOMP_GEN=<dir> overrides the generated-code dir, default <workdir>/gen)
# <workdir> must hold a native build's generated code (<workdir>/gen, made by tools/rebuild.sh). Output: <workdir>/dist-win/
# (megrecomp-run.exe + SDL2.dll + FFmpeg DLLs + OpenAL Soft + licences + run.bat). No game files are included: put the game's
# MEGalaxy.app folder (from Payload/ inside your IPA) into dist-win/game/ on the Windows machine.
# Requires (Debian/Ubuntu): g++-mingw-w64-x86-64-posix cmake ninja-build curl unzip.  Wine (optional) for a smoke test.
set -e
PROJ="$(cd "$(dirname "$0")/.." && pwd)"; W="$(cd "$1" && pwd)"; GEN="${MEGRECOMP_GEN:-$W/gen}"
D="$W/windeps"; mkdir -p "$D"; cd "$D"
SDL=SDL2-2.30.9; OAL=openal-soft-1.24.3-bin
# BtbN publishes FFmpeg release-branch builds under the rolling "latest" tag; n8.1 = FFmpeg 8.1.x, LGPL, shared.
FF=ffmpeg-n8.1-latest-win64-lgpl-shared-8.1
[ -d "$SDL" ] || { curl -sSLO https://github.com/libsdl-org/SDL/releases/download/release-2.30.9/SDL2-devel-2.30.9-mingw.tar.gz; tar xzf SDL2-devel-2.30.9-mingw.tar.gz; }
[ -d "$OAL" ] || { curl -sSLO https://github.com/kcat/openal-soft/releases/download/1.24.3/$OAL.zip; unzip -q -o $OAL.zip; }
[ -d "$FF" ] || { curl -sSLO https://github.com/BtbN/FFmpeg-Builds/releases/download/latest/$FF.zip; unzip -q -o $FF.zip; }
cd "$W"
cmake -S "$PROJ" -B build-win -G Ninja -DCMAKE_TOOLCHAIN_FILE="$PROJ/tools/mingw-w64.cmake" -DMEGRECOMP_GEN_DIR="$GEN" \
      -DSDL2_DIR="$D/$SDL/x86_64-w64-mingw32/lib/cmake/SDL2" -DFFMPEG_ROOT="$D/$FF" > /dev/null
cmake --build build-win --target megrecomp-run
O="$W/dist-win"; rm -rf "$O"; mkdir -p "$O/licenses" "$O/game"
cp build-win/megrecomp-run.exe "$O/"
x86_64-w64-mingw32-strip "$O/megrecomp-run.exe"
cp "$D/$SDL/x86_64-w64-mingw32/bin/SDL2.dll" "$O/"
for f in avformat-62 avcodec-62 avutil-60 swresample-6; do cp "$D/$FF/bin/$f.dll" "$O/"; done
cp "$D/$OAL/bin/Win64/soft_oal.dll" "$O/"
cp "$D/$FF/LICENSE.txt" "$O/licenses/FFmpeg-LICENSE.txt"; cp "$D/$OAL/COPYING" "$O/licenses/OpenAL-Soft-COPYING.txt" 2>/dev/null || true
cp "$D/$SDL/LICENSE.txt" "$O/licenses/SDL2-LICENSE.txt" 2>/dev/null || true
cp "$PROJ/runner/third_party/LICENSE-LiberationSans.txt" "$O/licenses/LiberationSans-OFL.txt"
cp "$GEN/lift_report.csv" "$O/"
cat > "$O/run.bat" <<'BAT'
@echo off
rem Mass Effect Galaxy (recompiled). Put the game's MEGalaxy.app folder (Payload\MEGalaxy.app inside your .ipa) into "game\".
cd /d "%~dp0"
if not exist "game\MEGalaxy.app\MEGalaxy" (
  echo Missing game files: copy MEGalaxy.app from Payload\ inside your .ipa into "%~dp0game\"
  pause
  exit /b 1
)
megrecomp-run.exe --macho "game\MEGalaxy.app\MEGalaxy" --report lift_report.csv --root "game\MEGalaxy.app" --docs saves --language en --realtime %*
if errorlevel 1 pause
BAT
mkdir -p "$O/saves"
cat > "$O/README.txt" <<'TXT'
Mass Effect Galaxy - Windows build of the static recompilation (megrecomp)

1. Copy the game: open your Mass_Effect_Galaxy .ipa with any zip tool and copy the folder Payload\MEGalaxy.app into the "game" folder here,
   so that game\MEGalaxy.app\MEGalaxy exists. No game files are included in this package.
   Supported copies: Mass Effect Galaxy 1.1, German build (com.ea.masseffectbvde) or English-region build (com.ea.masseffectbven).
   Another copy is refused at startup with a message (add --any-build to run.bat to try it anyway).
   run.bat starts the game in English (--language en); change it to de, fr or it for another language.
2. Double-click run.bat.

Cutscenes: story cutscenes can be skipped with a click, Esc, Enter, Space or gamepad A/B/Start (the logo movie cannot, as on the iPhone);
  add --skip-movies to run.bat to make every movie skippable.
Controls: mouse = touch; WASD or the gamepad's left stick = tilting the device; right stick moves a touch cursor, A or RB touches.
Saves and settings go to the "saves" folder.
Requires 64-bit Windows 10 or later and an OpenGL 2.1 capable GPU driver.
Third-party components: SDL2 (zlib licence), FFmpeg (LGPL 2.1, unmodified shared build), OpenAL Soft (LGPL 2.0), Liberation Sans font (SIL OFL 1.1) - see licenses\.
TXT
sed -i 's/$/\r/' "$O/run.bat" "$O/README.txt"          # CRLF for cmd.exe / Notepad
echo "packaged: $O"; ls -la "$O"
