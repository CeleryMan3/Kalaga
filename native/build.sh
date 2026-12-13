#!/bin/bash
# Cross-builds vicemp.dll (the game adapter) on Linux: clang-cl + lld-link against the xwin Windows SDK.
# Needs LLVM (set LLVM, default ../../llvm), ~/.cache/cargo-xwin/xwin and MinHook's sources (BSD-2-Clause).
# Monocypher (the encryption) is in ../third_party.
set -e
cd "$(dirname "$0")"
export PATH=${LLVM:-$(cd ../.. && pwd)/llvm}/bin:$PATH
X=$HOME/.cache/cargo-xwin/xwin
M=${MINHOOK:-$(cd ../.. && pwd)/trainer-src/minhook}
INC="/imsvc $X/crt/include /imsvc $X/sdk/include/ucrt /imsvc $X/sdk/include/um /imsvc $X/sdk/include/shared"
LIB="/libpath:$X/crt/lib/x86_64 /libpath:$X/sdk/lib/um/x86_64 /libpath:$X/sdk/lib/ucrt/x86_64"
CC="clang-cl --target=x86_64-pc-windows-msvc -fuse-ld=lld-link /nologo /O2 /MT /utf-8 $INC /DNOMINMAX /DWIN32_LEAN_AND_MEAN /D_CRT_SECURE_NO_WARNINGS"
O=out; rm -rf $O; mkdir -p $O/obj $O/mh
$CC -Wno-everything /FIintrin.h /c $M/src/buffer.c $M/src/hook.c $M/src/trampoline.c $M/src/hde/hde64.c /Fo$O/mh/
$CC -Wno-everything /c ../third_party/monocypher/monocypher.c /Fo$O/mh/
$CC /std:c++20 /EHa /W3 /DVMP_SOURCE=\"$(python3 ../tools/plugin_stamp.py)\" /I$M/include /I../engine /I../third_party/monocypher /LD hook.cpp plugin.cpp ../engine/client_core.cpp ../engine/crypto.cpp \
  $O/mh/buffer.obj $O/mh/hook.obj $O/mh/trampoline.obj $O/mh/hde64.obj $O/mh/monocypher.obj /Fo$O/obj/ /Fe$O/vicemp.dll \
  /link $LIB psapi.lib ws2_32.lib bcrypt.lib user32.lib gdi32.lib
ls -la $O/vicemp.dll
