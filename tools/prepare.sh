#!/bin/bash
# usage: tools/prepare.sh <game folder> [--chs]
#
# Generates the recompiled C++ projects from YOUR copy of the game. Everything
# game-derived goes to WinRecomp/local/farthest/, which git ignores:
#   Farthest2015.exe      copied from <game folder>, checked against the known SHA-256
#   project/              the Japanese build's generated code
#   Farthest2015_chs.exe  with --chs: the exe plus the Chinese patch's four byte changes
#   project_chs/          with --chs: the Chinese build's generated code
# Builds the WinRecomp tool first if WinRecomp/build has none. Needs CMake, Ninja
# and a C++20 compiler (Windows: WinLibs/MinGW-w64 GCC; see README).
set -e
cd "$(dirname "$0")/.."
GAME="$1"; [ -n "$GAME" ] && [ -f "$GAME/Farthest2015.exe" ] || { echo "usage: tools/prepare.sh <folder containing Farthest2015.exe> [--chs]"; exit 1; }
CHS=0; [ "$2" = --chs ] && CHS=1
EXPECTED=efb7ec8e00338376d37822880e7fb73ae86eca03895bf55a6b6826b1dda6a37f
EXPECTED_CHS=b596009ef89f3c9584701c055cf4b6608f1e00ac6c1a7963b846bd36cec83896

TOOL=WinRecomp/build/winrecomp; [ -f $TOOL.exe ] && TOOL=$TOOL.exe
if [ ! -f "$TOOL" ]; then
  # MinGW: link the C++ runtime statically, or another libstdc++ on PATH can break the tool
  STATIC=; case "$(uname -s)" in MINGW*|MSYS*) STATIC="-static -static-libgcc -static-libstdc++";; esac
  cmake -S WinRecomp -B WinRecomp/build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXE_LINKER_FLAGS="$STATIC"
  cmake --build WinRecomp/build --target winrecomp
  TOOL=WinRecomp/build/winrecomp; [ -f $TOOL.exe ] && TOOL=$TOOL.exe
fi
TOOL="$PWD/$TOOL"

W=WinRecomp/local/farthest; mkdir -p $W
cp "$GAME/Farthest2015.exe" $W/Farthest2015.exe
HASH=$(sha256sum $W/Farthest2015.exe | cut -d' ' -f1)
[ "$HASH" = $EXPECTED ] || { echo "Farthest2015.exe has SHA-256 $HASH; this port targets $EXPECTED (最果てのイマ COMPLETE, 2015)"; exit 1; }
cp game/pruned_seeds.txt game/hooks.txt game/hooks_chs.txt $W/
cd $W
OPTS="--seed-file pruned_seeds.txt --max-instructions 4000000 --trap-unsupported --fast"
[ -d project ] || "$TOOL" project Farthest2015.exe project $OPTS --hook-file hooks.txt
if [ $CHS = 1 ]; then
  cp Farthest2015.exe Farthest2015_chs.exe
  # The Chinese patch's loader changes four bytes of the image (file offsets):
  printf '\xeb'     | dd of=Farthest2015_chs.exe bs=1 seek=$((0x87252)) conv=notrunc 2>/dev/null   # 0x487E52 je  -> jmp
  printf '\x90\x90' | dd of=Farthest2015_chs.exe bs=1 seek=$((0xb9668)) conv=notrunc 2>/dev/null   # 0x4BA268 jne -> nop
  printf '\xeb'     | dd of=Farthest2015_chs.exe bs=1 seek=$((0xb0c8d)) conv=notrunc 2>/dev/null   # 0x4B188D jbe -> jmp
  printf '\x65'     | dd of=Farthest2015_chs.exe bs=1 seek=$((0xfece0)) conv=notrunc 2>/dev/null   # 0x5004E0 image size
  HASH=$(sha256sum Farthest2015_chs.exe | cut -d' ' -f1)
  [ "$HASH" = $EXPECTED_CHS ] || { echo "patched exe has SHA-256 $HASH, expected $EXPECTED_CHS"; exit 1; }
  [ -d project_chs ] || "$TOOL" project Farthest2015_chs.exe project_chs $OPTS --hook-file hooks_chs.txt
fi
echo "generated: $(ls -d project project_chs 2>/dev/null | tr '\n' ' ')in $W"
