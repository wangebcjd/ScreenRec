#!/usr/bin/env bash
# 使用 mingw-w64 交叉编译 ScreenRec.exe（在 Linux 上执行）
set -euo pipefail
cd "$(dirname "$0")"

CXX="${MINGW_CXX:-x86_64-w64-mingw32-g++-posix}"
WINDRES="${WINDRES:-x86_64-w64-mingw32-windres}"

mkdir -p build
"$WINDRES" -I src src/app.rc -O coff -o build/app.res

"$CXX" -Os -std=c++17 -mwindows \
    -ffunction-sections -fdata-sections -fno-rtti \
    -o ScreenRec.exe src/main.cpp build/app.res \
    -lmfplat -lmfreadwrite -lmfuuid \
    -lole32 -loleaut32 -luuid \
    -lgdi32 -luser32 -lshell32 -lcomctl32 -lshlwapi -lwinmm \
    -static -static-libgcc -static-libstdc++ \
    -Wl,--gc-sections -s

echo "已生成: ScreenRec.exe"
