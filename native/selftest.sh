#!/bin/bash
# Builds selftest.cpp and runs it under Wine: the plugin's code against a pretend game whose
# natives fault on purpose. Needs what build.sh needs, and wine. It keeps a Wine prefix of its
# own (WINEPREFIX, default ~/.cache/vicemp-selftest): never the game's.
# SERVER=127.0.0.1:PORT also connects to a running mp-server.
set -e
cd "$(dirname "$0")"
export PATH=${LLVM:-$(cd ../.. && pwd)/llvm}/bin:$PATH
X=$HOME/.cache/cargo-xwin/xwin
M=${MINHOOK:-$(cd ../.. && pwd)/trainer-src/minhook}
INC="/imsvc $X/crt/include /imsvc $X/sdk/include/ucrt /imsvc $X/sdk/include/um /imsvc $X/sdk/include/shared"
LIB="/libpath:$X/crt/lib/x86_64 /libpath:$X/sdk/lib/um/x86_64 /libpath:$X/sdk/lib/ucrt/x86_64"
CC="clang-cl --target=x86_64-pc-windows-msvc -fuse-ld=lld-link /nologo /O2 /MT /utf-8 $INC /DNOMINMAX /DWIN32_LEAN_AND_MEAN /D_CRT_SECURE_NO_WARNINGS"
O=out-test; rm -rf $O; mkdir -p $O/obj
# Every native id the plugin names gets a pretend one.
grep -oh "0x[0-9A-F]\{16\}ull" hook.hpp hook.cpp plugin.cpp | sort -u | sed '$!s/$/,/' > $O/selftest_ids.inc
$CC -Wno-everything /FIintrin.h /c $M/src/buffer.c $M/src/hook.c $M/src/trampoline.c $M/src/hde/hde64.c ../third_party/monocypher/monocypher.c /Fo$O/obj/ 
mkdir -p $O/our
$CC /std:c++20 /EHa /W3 -Wno-unused-function /I$O /I$M/include /I../engine /I../third_party/monocypher selftest.cpp ../engine/client_core.cpp ../engine/crypto.cpp \
  $O/obj/*.obj /Fo$O/our/ /Fe$O/selftest.exe /link $LIB psapi.lib ws2_32.lib bcrypt.lib user32.lib gdi32.lib
export WINEPREFIX=${WINEPREFIX:-$HOME/.cache/vicemp-selftest} WINEDEBUG=-all WINEDLLOVERRIDES="mscoree,mshtml=" 
unset DISPLAY WAYLAND_DISPLAY
[ -n "$SERVER" ] && export VICEMP_SERVER=$SERVER
cd $O
bad=0
for id in 6471F11FF69D8A77 D1F0E9882BD42914 6C660BB25792A0F9 42E65B68B32C7387 F7D1A79123E63D77 E2DA35F466854298 E5D157829F6B52FE; do
  VICEMP_CORE=$id wine ./selftest.exe core || bad=1
done
for t in cleanup-faults controls-fault optional frames speed repair thrown seat cars addresses; do wine ./selftest.exe $t || bad=1; done
[ $bad = 0 ] && echo "all passed" || { echo "FAILED (see $O/selftest.log)"; exit 1; }
