#!/bin/bash
# builds the Saturn app: run from anywhere, needs VitaSDK, cmake and ninja
cd "$(dirname "$0")/../.."   # the folder holding restv/
export VITASDK=${VITASDK:-C:/vitasdk/vitasdk}
export PATH=$VITASDK/bin:$PATH
[ -f b/CMakeCache.txt ] || cmake -S restv/vita -B b -G Ninja -DCMAKE_TOOLCHAIN_FILE=$VITASDK/share/vita.toolchain.cmake -DCMAKE_BUILD_TYPE=Release -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY > cfg.log 2>&1 || { tail -8 cfg.log; exit 1; }
cmake --build b -j 16 > build.log 2>&1; echo EXIT $?
[ -f b/eboot.bin ] && python3 restv/vita/tools/pack_vpk.py b 2>/dev/null || python restv/vita/tools/pack_vpk.py b   # (on Windows vita-pack-vpk fails)
grep -E "undefined reference|error|cannot find|FAILED" build.log | head -15; ls -la b/*.vpk b/eboot.bin 2>/dev/null
