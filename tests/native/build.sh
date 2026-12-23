#!/bin/sh
set -eu
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
SDK="$ROOT/sdk/1.0.2478.35"
OUT="$ROOT/tests/native/build"
mkdir -p "$OUT"
# import library of the loader's five exports
x86_64-w64-mingw32-dlltool -d "$ROOT/tests/native/WebView2Loader.def" -l "$OUT/libWebView2Loader.a"
CXX="x86_64-w64-mingw32-g++ -std=c++17 -O2 -Wall -Wno-unknown-pragmas -Wno-delete-non-virtual-dtor"
FLAGS="-static-libgcc -static-libstdc++ -static -municode -I $ROOT/tests/native/include -I $SDK/build/native/include"
$CXX $FLAGS -o "$OUT/test_smoke.exe" "$ROOT/tests/native/test_smoke.cpp" \
  -L "$OUT" -lWebView2Loader -lole32 -loleaut32 -luser32 -luuid
$CXX $FLAGS -o "$OUT/test_api.exe" "$ROOT/tests/native/test_api.cpp" \
  -L "$OUT" -lWebView2Loader -lole32 -loleaut32 -luser32 -luuid -lshlwapi
$CXX $FLAGS -o "$OUT/test_input.exe" "$ROOT/tests/native/test_input.cpp" \
  -L "$OUT" -lWebView2Loader -lole32 -loleaut32 -luser32 -luuid
$CXX $FLAGS -o "$OUT/test_extended.exe" "$ROOT/tests/native/test_extended.cpp" \
  -L "$OUT" -lWebView2Loader -lole32 -loleaut32 -luser32 -luuid -lshlwapi
$CXX $FLAGS -o "$OUT/test_behavior.exe" "$ROOT/tests/native/test_behavior.cpp" \
  -L "$OUT" -lWebView2Loader -lole32 -loleaut32 -luser32 -luuid -lws2_32
$CXX $FLAGS -o "$OUT/test_tls.exe" "$ROOT/tests/native/test_tls.cpp" \
  -L "$OUT" -lWebView2Loader -lole32 -loleaut32 -luser32 -luuid
$CXX $FLAGS -o "$OUT/test_shared_folder.exe" "$ROOT/tests/native/test_shared_folder.cpp" \
  -L "$OUT" -lWebView2Loader -lole32 -loleaut32 -luser32 -luuid
$CXX $FLAGS -o "$OUT/test_options.exe" "$ROOT/tests/native/test_options.cpp" \
  -L "$OUT" -lWebView2Loader -lole32 -loleaut32 -luser32 -luuid -lshlwapi
$CXX $FLAGS -o "$OUT/test_permissions.exe" "$ROOT/tests/native/test_permissions.cpp" \
  -L "$OUT" -lWebView2Loader -lole32 -loleaut32 -luser32 -luuid -lshlwapi
# the interfaces of a newer SDK (fetch-sdk.sh 1.0.4402.50): find, file system handles,
# Save As, notifications, screen capture, nested frames, workers
NEW_SDK="$ROOT/sdk/1.0.4402.50"
if [ -d "$NEW_SDK/build/native/include" ]; then
  $CXX -static-libgcc -static-libstdc++ -static -municode -I "$ROOT/tests/native/include" \
    -I "$NEW_SDK/build/native/include" -o "$OUT/test_newapi.exe" "$ROOT/tests/native/test_newapi.cpp" \
    -L "$OUT" -lWebView2Loader -lole32 -loleaut32 -luser32 -luuid -lshlwapi
else
  echo "test_newapi skipped: run fetch-sdk.sh 1.0.4402.50 for its SDK" >&2
fi
# 32-bit builds of the API tests, for applications under WoW64: an import library of the
# loader's exports, undecorated as in Microsoft's 32-bit WebView2Loader.dll
if command -v i686-w64-mingw32-g++ >/dev/null; then
  mkdir -p "$OUT/x86"
  printf '%s\n' "LIBRARY WebView2Loader.dll" EXPORTS CompareBrowserVersions@12 \
    CreateCoreWebView2Environment@4 CreateCoreWebView2EnvironmentWithOptions@16 \
    GetAvailableCoreWebView2BrowserVersionString@8 \
    GetAvailableCoreWebView2BrowserVersionStringWithOptions@12 > "$OUT/x86/WebView2Loader.def"
  i686-w64-mingw32-dlltool -k -d "$OUT/x86/WebView2Loader.def" -l "$OUT/x86/libWebView2Loader.a"
  CXX32="i686-w64-mingw32-g++ -std=c++17 -O2 -Wall -Wno-unknown-pragmas -Wno-delete-non-virtual-dtor"
  for t in test_api test_options test_permissions; do
    $CXX32 $FLAGS -o "$OUT/x86/$t.exe" "$ROOT/tests/native/$t.cpp" \
      -L "$OUT/x86" -lWebView2Loader -lole32 -loleaut32 -luser32 -luuid -lshlwapi
  done
fi
x86_64-w64-mingw32-gcc -O2 -Wall -o "$OUT/win_sendtext.exe" "$ROOT/tests/native/win_sendtext.c" -luser32
echo "built the tests in $OUT"
