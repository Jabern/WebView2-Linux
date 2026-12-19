#!/bin/bash
# probe.sh MODE LIST: run probe.exe on LIST.txt with our loader (MODE ours) or with Microsoft's
# loader and an Edge WebView2 runtime (MODE edge). Results go to $OUT/probe-MODE/LIST.out.
#
#   PREFIX      Wine prefix to run in
#   WINE_BIN    the Wine runtime's bin folder
#   PROBE_EXE   probe.exe, built as README.md says
#   SDK_LOADER  Microsoft's x64 WebView2Loader.dll (edge mode)
#   EDGE_DIR    Windows path of an Edge WebView2 runtime folder (edge mode)
#   EDGE_ARGS   extra browser arguments for Edge, as the application's launcher gives them
set -u
HERE=$(cd "$(dirname "$0")" && pwd); MODE=$1; LIST=$2
OUT=${OUT:-${TMPDIR:-/tmp}/wv2-parity}
: "${PREFIX:?set PREFIX}" "${WINE_BIN:?set WINE_BIN}" "${PROBE_EXE:?set PROBE_EXE}"
D=$OUT/probe-$MODE; mkdir -p "$D"; cp "$PROBE_EXE" "$D/probe.exe"; cp "$HERE/$LIST.txt" "$D/"
export WINEPREFIX=$PREFIX DISPLAY=${DISPLAY:-:0} WINEDEBUG=-all; unset WAYLAND_DISPLAY
rm -rf "$WINEPREFIX/drive_c/probe_ud"
if [ "$MODE" = edge ]; then
  cp "${SDK_LOADER:?set SDK_LOADER}" "$D/WebView2Loader.dll"
  export WINEDLLOVERRIDES="webview2loader=n;d3d9,d3d11,dxgi,d3d10core=b"
  export WEBVIEW2_BROWSER_EXECUTABLE_FOLDER="${EDGE_DIR:?set EDGE_DIR}"
  export WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS="${EDGE_ARGS:-}"
else
  rm -f "$D/WebView2Loader.dll"
fi
(cd "$D" && timeout "${TO:-300}" "$WINE_BIN/wine" probe.exe "$LIST.txt" 'C:\probe_ud' 2>/dev/null) |
  tr -d '\r' | grep -a -v -E 'pci id|MESA' > "$D/$LIST.out"
"$WINE_BIN/wineserver" -k 2>/dev/null
echo "$MODE $LIST: $(grep -c '^PROBE [0-9]' "$D/$LIST.out") results, $(grep -a '^BROWSER' "$D/$LIST.out")"
# compare: python3 cmp.py LIST.txt $OUT/probe-ours/LIST.out $OUT/probe-edge/LIST.out
