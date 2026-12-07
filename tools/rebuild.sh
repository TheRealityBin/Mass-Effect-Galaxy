#!/bin/sh
# NOTE: the output folder does not keep the executable bit; always invoke these scripts as `sh tools/NAME.sh`.
# Rebuild everything from the IPA: extract game, build Capstone + the lifter, lift the ARM binary to C++, build the runner and the difftest harness.
#   usage:  sh tools/rebuild.sh /path/to/Mass_Effect_Galaxy_1_1_ios_2_2_1.ipa [WORKDIR]
# The final compile is ~5-6 minutes on ONE core (38 generated shards, ~50 MB of C++). Environments that cap a command at 300 s must run this detached:
#   setsid nohup sh tools/rebuild.sh IPA WORK > WORK.log 2>&1 < /dev/null &      then poll the log until it prints "REBUILD DONE".
# Requires (Debian/Ubuntu): g++, cmake >= 3.20, ninja, git, unzip, libsdl2-dev, zlib1g-dev, libavformat-dev, libavcodec-dev, libavutil-dev, python3.  Runtime: libopenal1, xvfb (headless).  Missing ones are installed below.
set -e
IPA="$1"; WORK="${2:-$HOME/megwork}"; PROJ="$(cd "$(dirname "$0")/.." && pwd)"
[ -f "$IPA" ] || { echo "usage: $0 IPA [WORKDIR [VARIANT_IPA ...]]"; exit 2; }
shift; [ $# -gt 0 ] && shift
# Further IPAs are other builds of the same game version (e.g. another region): the code is lifted once from the first IPA and the
# words that differ are resolved at run time, so the one runner plays every listed build (lifter --variant).
VARIANT_IPAS="$*"
mkdir -p "$WORK"; cd "$WORK"; echo "project: $PROJ"; echo "work   : $WORK"

echo "== 1. dependencies =="
need=""; for t in g++ git unzip ninja cmake; do command -v $t >/dev/null 2>&1 || need="$need $t"; done
if [ -n "$need" ] || [ ! -f /usr/include/SDL2/SDL.h ] || [ ! -f /usr/include/zlib.h ] || [ ! -f /usr/include/x86_64-linux-gnu/libavformat/avformat.h -a ! -f /usr/include/libavformat/avformat.h ]; then
  if command -v apt-get >/dev/null 2>&1; then apt-get update -qq >/dev/null 2>&1 || true; apt-get install -y -qq g++ git unzip ninja-build cmake libsdl2-dev zlib1g-dev libavformat-dev libavcodec-dev libavutil-dev libopenal1 xvfb python3-pip >/dev/null 2>&1 || true; fi
  command -v ninja >/dev/null 2>&1 || pip install ninja --break-system-packages -q 2>/dev/null || true
  command -v cmake >/dev/null 2>&1 || pip install cmake --break-system-packages -q 2>/dev/null || true
fi
for t in g++ git unzip ninja cmake; do command -v $t >/dev/null 2>&1 || { echo "MISSING TOOL: $t"; exit 3; }; done

echo "== 2. extract the IPA =="
if [ ! -f app/Payload/MEGalaxy.app/MEGalaxy ]; then mkdir -p app; unzip -q -o "$IPA" -d app; fi
BIN="$WORK/app/Payload/MEGalaxy.app/MEGalaxy"; [ -f "$BIN" ] || { echo "binary not found after extraction"; exit 4; }
VARGS=""; n=0
for V in $VARIANT_IPAS; do
  n=$((n+1)); mkdir -p "variants/$n"
  [ -f "variants/$n/MEGalaxy" ] || unzip -q -o -j "$V" 'Payload/MEGalaxy.app/MEGalaxy' -d "variants/$n"
  VARGS="$VARGS --variant $WORK/variants/$n/MEGalaxy"; echo "variant $n: $V"
done

echo "== 3. Capstone 5.0.3 (ARM only) =="
if [ ! -f capstone/build/libcapstone.a ]; then
  [ -d capstone ] || git clone -q --depth 1 --branch 5.0.3 https://github.com/capstone-engine/capstone.git
  cmake -S capstone -B capstone/build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCAPSTONE_ARCHS="ARM" -DCAPSTONE_BUILD_TESTS=OFF -DCAPSTONE_BUILD_CSTOOL=OFF -DCAPSTONE_BUILD_SHARED_LIBS=OFF >/dev/null
  cmake --build capstone/build >/dev/null
fi

echo "== 4. build the lifter =="
cmake -S "$PROJ" -B build -G Ninja -DCAPSTONE_ROOT="$WORK/capstone" >/dev/null
cmake --build build --target megrecomp-lift

echo "== 5. read the function list from the game, lift the ARM binary to C++ (gen/) =="
python3 -I "$PROJ/tools/gen_manifest.py" "$BIN" "$WORK/data"          # function list + import list, read from YOUR copy of the game
build/megrecomp-lift --macho "$BIN" --manifest "$WORK/data/function_manifest.csv" --imports "$WORK/data/imports.csv" --out gen $VARGS

echo "== 6. build the runner and the difftest harness (the long step) =="
cmake -S "$PROJ" -B build2 -G Ninja -DCAPSTONE_ROOT="$WORK/capstone" -DMEGRECOMP_GEN_DIR="$WORK/gen" >/dev/null
cmake --build build2 --target megrecomp-run megrecomp-difftest
echo "REBUILD DONE: $WORK/build2/megrecomp-run"
